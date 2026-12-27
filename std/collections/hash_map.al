// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// `alcy/std/collections`: a hash table from `K` keys to owned values.

// A map keyed by `K: Hash + Eq`: the digest picks a group and equality
// resolves the candidates inside it.
// Keys move into the table, so the table owns them: changing or ending
// the value an entry was inserted from leaves the entry alone. Values
// move with the table, and `remove`, `clear`, and the map's own
// destructor end the keys and values they release.
//
// The table is flat open addressing in groups of eight slots. One
// allocated block holds three regions: a control word per group, then
// the keys, then the values. A control byte is empty (0x80), removed
// (0xfe), or the digest's low seven bits, so one word compare screens
// a whole group before any key equality runs. A lookup probes groups
// along a triangular sequence and stops at the first group holding an
// empty slot; a group whose slots are all spoken for leaves a removed
// byte behind so the walk keeps going. The table never fills past
// seven eighths, and the empty slots it holds are the budget insert
// spends: writing over a removed slot is free, and only running out of
// empties triggers a rehash, which clears the removed bytes too.
//
// Nothing bounds `V`: only the key needs a digest and equality, so a
// caller chooses what the map holds without declaring a capability.

// The control word spells its eight bytes low first: byte i is slot
// `group * 8 + i`. Every target alcy builds for is little-endian, and
// the byte order is part of the table's design, not the host's.
const EMPTY_WORD: u64 := 0x8080808080808080u64
const LSB_WORD: u64 := 0x0101010101010101u64
const MSB_WORD: u64 := 0x8080808080808080u64
const EMPTY_BYTE: u64 := 0x80u64
const REMOVED_BYTE: u64 := 0xfeu64

pub struct HashMap<K, V, A: Allocator = Global> {
  key_block: Block,
  keys: &mut MaybeUninit<K>,
  value_block: Block,
  values: &mut MaybeUninit<V>,
  state_block: Block,
  states: &mut MaybeUninit<u64>,
  len: usize,
  growth_left: usize,
  cap: usize,
  alloc: A,
}

// The power of two that backs `n` inserts at the seven-eighths load,
// never below one group. The byte total a table of that size needs is
// refused before the allocator sees it.
fn slots_for(n: usize) -> usize {
  if n == 0 {
    ret 0
  }
  if n > wrapping_sub(0 as usize, 1 as usize) / 8 {
    panic("capacity overflow")
  }
  cap := next_pow2((n * 8 + 6) / 7)
  if cap < 8 {
    ret 8
  }
  ret cap
}

// The smallest power of two that reaches `n`, refusing the range a
// further doubling would leave.
fn next_pow2(n: usize) -> usize {
  mut cap := 1 as usize
  while cap < n {
    if cap > wrapping_sub(0 as usize, 1 as usize) / 2 {
      panic("capacity overflow")
    }
    cap = cap * 2
  }
  ret cap
}

// The entries a table of `cap` slots holds before it rehashes.
fn growth_for(cap: usize) -> usize {
  ret cap - cap / 8
}

// The block's word count: one control byte per slot, then the keys,
// then the values. `cap` is a power of two of at least eight, so the
// byte total stays a multiple of eight and every region lands on its
// own alignment.
fn block_words<K, V>(cap: usize) -> usize {
  per := 1 + size_of::<K>() + size_of::<V>()
  if cap > wrapping_sub(0 as usize, 1 as usize) / per {
    panic("capacity overflow")
  }
  ret cap * per / 8
}

// The first slot of a match word: the lowest byte with its top bit
// set. The caller holds a non-zero word, and the scan stops at the
// word's end as well, so a zero word reads as zero rather than
// stepping shifts past the width.
fn first_slot(bits: u64) -> usize {
  mut w := bits
  mut i := 0 as usize
  while w != 0u64 && (w & 0xffu64) == 0u64 {
    w = w >> 8u64
    i = i + 1
  }
  ret i
}

// Spells one slot's control byte into a table's words.
fn write_ctrl(states: &mut MaybeUninit<u64>, slot: usize, byte: u64) {
  group := slot / 8
  shift := ((slot % 8) * 8) as u64
  mut word := *unsafe { uninit_ref(elem_ref(states, group)) }
  word = (word & ~(0xffu64 << shift)) | (byte << shift)
  unsafe { uninit_write(elem_ptr(states, group), word) }
}

// The slots of a word whose digest tail matches `tail`. A match is a
// candidate, not a verdict: equality on the key decides.
fn match_tail(word: u64, tail: u64) -> u64 {
  v := word ^ (LSB_WORD * tail)
  ret (wrapping_sub(v, LSB_WORD) & (~v)) & MSB_WORD
}

// The slots of a word that are empty.
fn match_empty(word: u64) -> u64 {
  ret (word & (~(word << 6u64))) & MSB_WORD
}

// The first empty slot of the group sequence a digest opens, walking
// until one appears. A fresh table has no removed bytes, so placement
// needs nothing else.
fn fresh_slot(states: &MaybeUninit<u64>, groups: usize, digest: u64) -> usize {
  mut group := ((digest >> 7u64) as usize) & (groups - 1)
  mut stride := 0 as usize
  mut found := false
  mut slot := 0 as usize
  while !found {
    word := *unsafe { uninit_ref(elem_ref(states, group)) }
    empty := match_empty(word)
    if empty != 0u64 {
      slot = group * 8 + first_slot(empty)
      found = true
    } else {
      stride = stride + 1
      group = (group + stride) & (groups - 1)
    }
  }
  ret slot
}

impl<K, V, A: Allocator> HashMap<K, V, A> {
  // A new table over the allocator it is given. The regions start
  // empty, which is the container's "no room yet" the spec grants for
  // size zero.
  pub fn new_in(alloc: A) -> HashMap<K, V, A> {
    ret HashMap::<K, V, A>::with_capacity_in(0, alloc)
  }

  // Reserves room for `n` entries over the allocator it is given,
  // without changing the length. The table grows at seven eighths
  // occupancy, so the slots are the smallest power of two that keeps
  // `n` inserts from rehashing, and one group is the floor. A zero
  // `n` still yields a distinct, freeable block, like `Vec`.
  pub fn with_capacity_in(n: usize, alloc: A) -> HashMap<K, V, A> {
    cap := slots_for(n)
    key_block := match alloc.allocate(element_layout::<K>(cap)) {
      Result::Ok(block) => block,
      Result::Err(_) => handle_alloc_error(),
    }
    keys := unsafe { &mut *(slice_ptr_mut(key_block.mem) as *mut MaybeUninit<K>) }
    value_block := match alloc.allocate(element_layout::<V>(cap)) {
      Result::Ok(block) => block,
      Result::Err(_) => handle_alloc_error(),
    }
    values := unsafe { &mut *(slice_ptr_mut(value_block.mem) as *mut MaybeUninit<V>) }
    state_block := match alloc.allocate(element_layout::<u64>(cap / 8)) {
      Result::Ok(block) => block,
      Result::Err(_) => handle_alloc_error(),
    }
    states := unsafe { &mut *(slice_ptr_mut(state_block.mem) as *mut MaybeUninit<u64>) }
    unsafe { memset(&mut *states, 0x80 as u8, cap / 8) }
    ret HashMap {
      key_block: key_block,
      keys: keys,
      value_block: value_block,
      values: values,
      state_block: state_block,
      states: states,
      len: 0,
      growth_left: growth_for(cap),
      cap: cap,
      alloc: alloc,
    }
  }
}

// The default allocator's constructors, on the instantiation the
// omitted argument spells.
impl<K: Hash + Eq, V> HashMap<K, V, Global> {
  pub fn new() -> HashMap<K, V, Global> {
    ret HashMap::<K, V, Global>::with_capacity(0)
  }

  // Reserves room for `n` entries without changing the length.
  pub fn with_capacity(n: usize) -> HashMap<K, V, Global> {
    ret HashMap::<K, V, Global>::with_capacity_in(n, Global {})
  }
}

impl<K: Hash + Eq, V, A: Allocator> HashMap<K, V, A> {
  pub fn len(self: &Self) -> usize {
    ret self.len
  }

  pub fn is_empty(self: &Self) -> bool {
    ret self.len == 0
  }

  // The entries the table holds without rehashing: seven eighths of
  // the slots, not the slot count itself.
  pub fn capacity(self: &Self) -> usize {
    ret self.cap - self.cap / 8
  }

  // Shared cursors over the live entries. The borrows of the three
  // regions are what keep an entry readable while the cursor lives.
  pub fn iter(self: &Self) -> HashMapEntryIter<K, V> {
    ret HashMapEntryIter {
      keys: self.keys,
      values: self.values,
      states: self.states,
      cap: self.cap,
      pos: 0,
    }
  }

  pub fn keys(self: &Self) -> HashMapKeys<K, V> {
    ret HashMapKeys { keys: self.keys, states: self.states, cap: self.cap, pos: 0 }
  }

  pub fn values(self: &Self) -> HashMapValues<K, V> {
    ret HashMapValues { values: self.values, states: self.states, cap: self.cap, pos: 0 }
  }

  // The control byte of one slot: the digest tail of a full slot, or
  // the empty or removed spelling.
  fn ctrl_byte(self: &Self, slot: usize) -> u64 {
    word := self.states_word(slot / 8)
    ret (word >> (((slot % 8) * 8) as u64)) & 0xffu64
  }

  // The slot holding `key`, or the slot a missing key goes to: the
  // first removed byte on the walk, or the empty slot that ends it.
  // The table always holds an empty slot, so the walk terminates.
  fn locate(self: &Self, key: &K, digest: HashDigest) -> Probe {
    groups := self.cap / 8
    bits := digest.bits()
    mut group := ((bits >> 7u64) as usize) & (groups - 1)
    mut stride := 0 as usize
    mut removed := self.cap
    loop {
      word := self.states_word(group)
      tail := bits & 0x7fu64
      mut bits := match_tail(word, tail)
      while bits != 0u64 {
        slot := group * 8 + first_slot(bits)
        stored := unsafe { uninit_ref(elem_ref(self.keys, slot)) }
        if *stored == *key {
          ret Probe::Present(slot)
        }
        bits = bits & wrapping_sub(bits, 1u64)
      }
      empty := match_empty(word)
      if empty != 0u64 {
        if removed != self.cap {
          ret Probe::Insert(removed)
        }
        ret Probe::Insert(group * 8 + first_slot(empty))
      }
      if removed == self.cap {
        // No empty slot in this group, so every spoken-for byte is a
        // removed one: the first is where a fresh key can land.
        spoken := word & MSB_WORD
        if spoken != 0u64 {
          removed = group * 8 + first_slot(spoken)
        }
      }
      stride = stride + 1
      group = (group + stride) & (groups - 1)
    }
  }

  // The slot an insert uses, growing first when a fresh key would
  // spend the last empty slot. A key that is already present keeps its
  // slot either way.
  fn insert_slot(mut self: &mut Self, key: &K, digest: HashDigest) -> usize {
    if self.cap == 0 {
      self.grow()
    }
    mut slot := 0 as usize
    mut placed := false
    match self.locate(key, digest) {
      Probe::Present(at) => {
        slot = at
        placed = true
      }
      Probe::Insert(at) => {
        slot = at
      }
    }
    if !placed && self.ctrl_byte(slot) == EMPTY_BYTE && self.growth_left == 0 {
      self.grow()
      match self.locate(key, digest) {
        Probe::Insert(at) => {
          slot = at
        }
        Probe::Present(_) => {
          panic("the key reappeared after a rehash")
        }
      }
    }
    ret slot
  }

  // The value under `key`, or `None`. The result borrows the map, so
  // the entry stays put while it is read; the key is only borrowed,
  // never consumed by a lookup.
  pub fn get(self: &Self, key: &K) -> Option<&V> {
    if self.cap == 0 {
      ret Option::None
    }
    match self.locate(key, key.hash()) {
      Probe::Present(slot) => {
        ret Option::Some(unsafe { uninit_ref(elem_ref(self.values, slot)) })
      }
      Probe::Insert(_) => {
        ret Option::None
      }
    }
  }

  // The value under `key` as a mutable reference, or `None`.
  pub fn get_mut(mut self: &mut Self, key: &K) -> Option<&mut V> {
    if self.cap == 0 {
      ret Option::None
    }
    match self.locate(key, key.hash()) {
      Probe::Present(slot) => {
        ret Option::Some(unsafe { uninit_assume(elem_ptr(self.values, slot)) })
      }
      Probe::Insert(_) => {
        ret Option::None
      }
    }
  }

  // The value under `key`, inserting `value` first when the key is
  // absent. The incoming key and value end here on a hit; on a miss
  // the key moves into the new entry.
  pub fn get_or_insert(mut self: &mut Self, key: K, value: V) -> &mut V {
    digest := key.hash()
    slot := self.insert_slot(&key, digest)
    byte := self.ctrl_byte(slot)
    if byte != EMPTY_BYTE && byte != REMOVED_BYTE {
      dead_key := key
      dead_value := value
    } else {
      if byte == EMPTY_BYTE {
        self.growth_left = self.growth_left - 1
      }
      unsafe { uninit_write(elem_ptr(self.keys, slot), key) }
      unsafe { uninit_write(elem_ptr(self.values, slot), value) }
      self.set_ctrl(slot, digest.bits() & 0x7fu64)
      self.len = self.len + 1
    }
    ret unsafe { uninit_assume(elem_ptr(self.values, slot)) }
  }

  // The value for `key`, inserting `make()`'s when absent, so the
  // default is only built on a miss.
  pub fn get_or_insert_with(mut self: &mut Self, key: K, make: () -> V) -> &mut V {
    digest := key.hash()
    slot := self.insert_slot(&key, digest)
    byte := self.ctrl_byte(slot)
    if byte != EMPTY_BYTE && byte != REMOVED_BYTE {
      dead_key := key
    } else {
      if byte == EMPTY_BYTE {
        self.growth_left = self.growth_left - 1
      }
      value := make()
      unsafe { uninit_write(elem_ptr(self.keys, slot), key) }
      unsafe { uninit_write(elem_ptr(self.values, slot), value) }
      self.set_ctrl(slot, digest.bits() & 0x7fu64)
      self.len = self.len + 1
    }
    ret unsafe { uninit_assume(elem_ptr(self.values, slot)) }
  }

  // The entry for `key`: the value when present, or the map and key to
  // fill when absent.
  pub fn entry(mut self: &mut Self, key: K) -> Entry<K, V, A> {
    if self.cap != 0 {
      match self.locate(&key, key.hash()) {
        Probe::Present(slot) => {
          dead_key := key
          ret Entry::Occupied(unsafe { uninit_assume(elem_ptr(self.values, slot)) })
        }
        Probe::Insert(_) => {}
      }
    }
    ret Entry::Vacant(self, key)
  }

  // Whether the map holds `key`. The key is only borrowed.
  pub fn contains(self: &Self, key: &K) -> bool {
    if self.cap == 0 {
      ret false
    }
    match self.locate(key, key.hash()) {
      Probe::Present(_) => {
        ret true
      }
      Probe::Insert(_) => {
        ret false
      }
    }
  }

  // Inserts `value` under `key`, replacing and returning the value
  // already there, if any. On a hit the stored key stays and the
  // incoming one ends here.
  pub fn insert(mut self: &mut Self, key: K, value: V) -> Option<V> {
    digest := key.hash()
    slot := self.insert_slot(&key, digest)
    byte := self.ctrl_byte(slot)
    if byte != EMPTY_BYTE && byte != REMOVED_BYTE {
      old := unsafe { *uninit_assume(elem_ptr(self.values, slot)) }
      dead_key := key
      unsafe { uninit_write(elem_ptr(self.values, slot), value) }
      ret Option::Some(old)
    }
    if byte == EMPTY_BYTE {
      self.growth_left = self.growth_left - 1
    }
    unsafe { uninit_write(elem_ptr(self.keys, slot), key) }
    unsafe { uninit_write(elem_ptr(self.values, slot), value) }
    self.set_ctrl(slot, digest.bits() & 0x7fu64)
    self.len = self.len + 1
    ret Option::None
  }

  // Removes the entry and returns its value; the key is ended. A
  // group that keeps an empty slot takes this one back as empty, so
  // the empty budget grows; a group whose slots were all spoken for
  // leaves a removed byte, because a key may live past it on a walk.
  pub fn remove(mut self: &mut Self, key: &K) -> Option<V> {
    if self.cap == 0 {
      ret Option::None
    }
    match self.locate(key, key.hash()) {
      Probe::Present(slot) => {
        old := unsafe { *uninit_assume(elem_ptr(self.values, slot)) }
        dead_key := unsafe { *uninit_assume(elem_ptr(self.keys, slot)) }
        if match_empty(self.states_word(slot / 8)) != 0u64 {
          self.set_ctrl(slot, EMPTY_BYTE)
          self.growth_left = self.growth_left + 1
        } else {
          self.set_ctrl(slot, REMOVED_BYTE)
        }
        self.len = self.len - 1
        ret Option::Some(old)
      }
      Probe::Insert(_) => {
        ret Option::None
      }
    }
  }

  // Ends every entry, keeping the room already reserved.
  pub fn clear(mut self: &mut Self) {
    mut g := 0 as usize
    while g < self.cap / 8 {
      mut bits := (~self.states_word(g)) & MSB_WORD
      while bits != 0u64 {
        slot := g * 8 + first_slot(bits)
        dead_key := unsafe { *uninit_assume(elem_ptr(self.keys, slot)) }
        dead_value := unsafe { *uninit_assume(elem_ptr(self.values, slot)) }
        bits = bits & wrapping_sub(bits, 1u64)
      }
      g = g + 1
    }
    unsafe { memset(self.states, 0x80 as u8, self.cap / 8) }
    self.len = 0
    self.growth_left = growth_for(self.cap)
  }

  // Moves to a table twice the size, or to a first table of one
  // group, rehashing the live entries into it. The fresh table holds
  // no removed bytes, so placement walks to the first empty slot.
  fn grow(mut self: &mut Self) {
    mut next := self.cap * 2
    if self.cap == 0 {
      next = 8
    }
    old_key_layout := element_layout::<K>(self.cap)
    old_value_layout := element_layout::<V>(self.cap)
    old_state_layout := element_layout::<u64>(self.cap / 8)
    key_block := match self.alloc.allocate(element_layout::<K>(next)) {
      Result::Ok(block) => block,
      Result::Err(_) => handle_alloc_error(),
    }
    keys := unsafe { &mut *(slice_ptr_mut(key_block.mem) as *mut MaybeUninit<K>) }
    value_block := match self.alloc.allocate(element_layout::<V>(next)) {
      Result::Ok(block) => block,
      Result::Err(_) => handle_alloc_error(),
    }
    values := unsafe { &mut *(slice_ptr_mut(value_block.mem) as *mut MaybeUninit<V>) }
    state_block := match self.alloc.allocate(element_layout::<u64>(next / 8)) {
      Result::Ok(block) => block,
      Result::Err(_) => handle_alloc_error(),
    }
    states := unsafe { &mut *(slice_ptr_mut(state_block.mem) as *mut MaybeUninit<u64>) }
    unsafe { memset(&mut *states, 0x80 as u8, next / 8) }
    groups := next / 8
    mut g := 0 as usize
    while g < self.cap / 8 {
      mut bits := (~self.states_word(g)) & MSB_WORD
      while bits != 0u64 {
        slot := g * 8 + first_slot(bits)
        k := unsafe { *uninit_assume(elem_ptr(self.keys, slot)) }
        v := unsafe { *uninit_assume(elem_ptr(self.values, slot)) }
        digest := k.hash()
        at := fresh_slot(states, groups, digest.bits())
        unsafe { uninit_write(elem_ptr(keys, at), k) }
        unsafe { uninit_write(elem_ptr(values, at), v) }
        write_ctrl(states, at, digest.bits() & 0x7fu64)
        bits = bits & wrapping_sub(bits, 1u64)
      }
      g = g + 1
    }
    old_states := replace(&mut self.state_block, state_block)
    old_values := replace(&mut self.value_block, value_block)
    old_keys := replace(&mut self.key_block, key_block)
    self.keys = unsafe { &mut *(slice_ptr_mut(self.key_block.mem) as *mut MaybeUninit<K>) }
    self.values = unsafe { &mut *(slice_ptr_mut(self.value_block.mem) as *mut MaybeUninit<V>) }
    self.states = unsafe { &mut *(slice_ptr_mut(self.state_block.mem) as *mut MaybeUninit<u64>) }
    unsafe { self.alloc.deallocate(old_states, old_state_layout) }
    unsafe { self.alloc.deallocate(old_values, old_value_layout) }
    unsafe { self.alloc.deallocate(old_keys, old_key_layout) }
    self.cap = next
    self.growth_left = growth_for(next) - self.len
  }
}

// A located key: the slot it holds, or the slot a fresh key takes.
enum Probe {
  Present(usize),
  Insert(usize),
}

impl<K, V, A: Allocator> HashMap<K, V, A> {
  fn states_word(self: &Self, group: usize) -> u64 {
    ret *unsafe { uninit_ref(elem_ref(self.states, group)) }
  }

  fn set_ctrl(mut self: &mut Self, slot: usize, byte: u64) {
    write_ctrl(self.states, slot, byte)
  }

  // Iteration primitive for `HashSetIntoIter`: takes the first live
  // key at or after `pos` out of the table and returns it with the
  // next position to scan. The slot goes back to empty, so the length
  // and the empty budget stay true as it is taken; the map is left
  // holding exactly the keys nobody took.
  pub fn take_key(mut self: &mut Self, pos: usize) -> Option<(usize, K)> {
    mut at := pos
    while at < self.cap {
      if self.ctrl_byte(at) < 0x80u64 {
        k := unsafe { *uninit_assume(elem_ptr(self.keys, at)) }
        self.set_ctrl(at, EMPTY_BYTE)
        self.len = self.len - 1
        self.growth_left = self.growth_left + 1
        ret Option::Some((at + 1, k))
      }
      at = at + 1
    }
    ret Option::None
  }

  // Ends every entry and releases the table.
  pub fn drop(self: HashMap<K, V>) {
    mut g := 0 as usize
    while g < self.cap / 8 {
      mut bits := (~self.states_word(g)) & MSB_WORD
      while bits != 0u64 {
        slot := g * 8 + first_slot(bits)
        dead_key := unsafe { *uninit_assume(elem_ptr(self.keys, slot)) }
        dead_value := unsafe { *uninit_assume(elem_ptr(self.values, slot)) }
        bits = bits & wrapping_sub(bits, 1u64)
      }
      g = g + 1
    }
    state_layout := element_layout::<u64>(self.cap / 8)
    value_layout := element_layout::<V>(self.cap)
    key_layout := element_layout::<K>(self.cap)
    unsafe { self.alloc.deallocate(self.state_block, state_layout) }
    unsafe { self.alloc.deallocate(self.value_block, value_layout) }
    unsafe { self.alloc.deallocate(self.key_block, key_layout) }
  }
}

// The first live slot at or after `pos`, or `cap` when there is none.
// Whole groups at a time: the word's full slots at or above the byte
// the position names, then the next group.
fn next_live(states: &MaybeUninit<u64>, cap: usize, pos: usize) -> usize {
  mut at := pos
  while at < cap {
    word := *unsafe { uninit_ref(elem_ref(states, at / 8)) }
    mut bits := (~word) & MSB_WORD
    bits = bits & ~((1u64 << (((at % 8) * 8) as u64)) - 1u64)
    if bits != 0u64 {
      ret (at / 8) * 8 + first_slot(bits)
    }
    at = (at / 8 + 1) * 8
  }
  ret cap
}

// A shared cursor over a map's entries, yielding the key and value by
// reference.
pub struct HashMapEntryIter<K, V> {
  keys: &MaybeUninit<K>,
  values: &MaybeUninit<V>,
  states: &MaybeUninit<u64>,
  cap: usize,
  pos: usize,
}

impl<K, V> HashMapEntryIter<K, V> {
  pub fn into_iter(self: HashMapEntryIter<K, V>) -> HashMapEntryIter<K, V> {
    ret self
  }
}

impl<K, V> Iterator < (&K, &V) > for HashMapEntryIter<K, V> {
  fn next(mut self: &mut Self) -> Option<(&K, &V)> {
    self.pos = next_live(self.states, self.cap, self.pos)
    if self.pos >= self.cap {
      ret Option::None
    }
    k := unsafe { uninit_ref(elem_ref(self.keys, self.pos)) }
    v := unsafe { uninit_ref(elem_ref(self.values, self.pos)) }
    self.pos = self.pos + 1
    ret Option::Some((k, v))
  }
}

// A shared cursor over a map's keys.
pub struct HashMapKeys<K, V> {
  keys: &MaybeUninit<K>,
  states: &MaybeUninit<u64>,
  cap: usize,
  pos: usize,
}

impl<K, V> HashMapKeys<K, V> {
  pub fn into_iter(self: HashMapKeys<K, V>) -> HashMapKeys<K, V> {
    ret self
  }
}

impl<K, V> Iterator < &K > for HashMapKeys<K, V> {
  fn next(mut self: &mut Self) -> Option<&K> {
    self.pos = next_live(self.states, self.cap, self.pos)
    if self.pos >= self.cap {
      ret Option::None
    }
    k := unsafe { uninit_ref(elem_ref(self.keys, self.pos)) }
    self.pos = self.pos + 1
    ret Option::Some(k)
  }
}

// A shared cursor over a map's values.
pub struct HashMapValues<K, V> {
  values: &MaybeUninit<V>,
  states: &MaybeUninit<u64>,
  cap: usize,
  pos: usize,
}

impl<K, V> HashMapValues<K, V> {
  pub fn into_iter(self: HashMapValues<K, V>) -> HashMapValues<K, V> {
    ret self
  }
}

impl<K, V> Iterator < &V > for HashMapValues<K, V> {
  fn next(mut self: &mut Self) -> Option<&V> {
    self.pos = next_live(self.states, self.cap, self.pos)
    if self.pos >= self.cap {
      ret Option::None
    }
    v := unsafe { uninit_ref(elem_ref(self.values, self.pos)) }
    self.pos = self.pos + 1
    ret Option::Some(v)
  }
}

// Consumes the map; the cursor owns the entries that remain.
impl<K: Hash + Eq, V, A: Allocator> HashMap<K, V, A> {
  pub fn into_iter(self: HashMap<K, V, A>) -> HashMapIntoIter<K, V, A> {
    ret into_iter_of::<K, V, A>(self)
  }
}

// Free constructor so generic code in another module can take a
// consuming cursor without method lookup on a generic receiver.
pub fn into_iter_of<K, V, A: Allocator>(m: HashMap<K, V, A>) -> HashMapIntoIter<K, V, A> {
  ret HashMapIntoIter { m: m, pos: 0 }
}

// A consuming cursor over a map. The taken entry leaves as its key and
// value, and the slot it held reads empty again, so the map's own
// destructor ends exactly the entries a loop never took and releases
// the three regions through the stored allocator.
pub struct HashMapIntoIter<K, V, A: Allocator = Global> {
  m: HashMap<K, V, A>,
  pos: usize,
}

impl<K, V, A: Allocator> HashMapIntoIter<K, V, A> {
  pub fn into_iter(self: HashMapIntoIter<K, V, A>) -> HashMapIntoIter<K, V, A> {
    ret self
  }

  pub fn drop(self: HashMapIntoIter<K, V, A>) {
    unsafe { drop_in_place::<HashMap<K, V, A>>(&mut self.m) }
  }
}

impl<K, V, A: Allocator> Iterator < (K, V) > for HashMapIntoIter<K, V, A> {
  fn next(mut self: &mut Self) -> Option<(K, V)> {
    at := next_live(self.m.states, self.m.cap, self.pos)
    if at >= self.m.cap {
      ret Option::None
    }
    // The slot reads empty before the pair moves out, so the map's own
    // destructor - which this cursor's ends with - walks only the
    // entries nobody took, and the moved pair carries no loan against
    // the write.
    self.m.set_ctrl(at, EMPTY_BYTE)
    k := unsafe { *uninit_assume(elem_ptr(self.m.keys, at)) }
    v := unsafe { *uninit_assume(elem_ptr(self.m.values, at)) }
    self.pos = at + 1
    ret Option::Some((k, v))
  }
}

// `m[key]` reads and writes the value under `key`, panicking when the
// key is absent. The lookup is the table's own: the digest opens a
// group and equality resolves the candidates inside it.
impl<K: Hash + Eq, V, A: Allocator> Index < K, V > for HashMap<K, V, A> {
  fn index(self: &Self, i: K) -> &V {
    if self.cap == 0 {
      panic("HashMap has no entry for the key")
    }
    match self.locate(&i, i.hash()) {
      Probe::Present(slot) => {
        ret unsafe { uninit_ref(elem_ref(self.values, slot)) }
      }
      Probe::Insert(_) => {
        panic("HashMap has no entry for the key")
      }
    }
  }
}

impl<K: Hash + Eq, V, A: Allocator> IndexMut < K, V > for HashMap<K, V, A> {
  fn index_mut(mut self: &mut Self, i: K) -> &mut V {
    if self.cap == 0 {
      panic("HashMap has no entry for the key")
    }
    match self.locate(&i, i.hash()) {
      Probe::Present(slot) => {
        ret unsafe { uninit_assume(elem_ptr(self.values, slot)) }
      }
      Probe::Insert(_) => {
        panic("HashMap has no entry for the key")
      }
    }
  }
}

// `==` compares the live entries: same length, and every key of one
// map present in the other with an equal value. Keys compare through
// `Eq` and values through `PartialEq`.
impl<K: Hash + Eq, V: PartialEq, A: Allocator> PartialEq for HashMap<K, V, A> {
  fn eq(self: &Self, other: &Self) -> bool {
    if self.len() != other.len() {
      ret false
    }
    mut g := 0 as usize
    while g < self.cap / 8 {
      mut bits := (~self.states_word(g)) & MSB_WORD
      while bits != 0u64 {
        slot := g * 8 + first_slot(bits)
        key := unsafe { uninit_ref(elem_ref(self.keys, slot)) }
        mine := unsafe { uninit_ref(elem_ref(self.values, slot)) }
        mut found := false
        mut h := 0 as usize
        while h < other.cap / 8 && !found {
          mut other_bits := (~other.states_word(h)) & MSB_WORD
          while other_bits != 0u64 && !found {
            other_slot := h * 8 + first_slot(other_bits)
            other_key := unsafe { uninit_ref(elem_ref(other.keys, other_slot)) }
            if *key == *other_key {
              other_value := unsafe { uninit_ref(elem_ref(other.values, other_slot)) }
              if *other_value != *mine {
                ret false
              }
              found = true
            }
            other_bits = other_bits & wrapping_sub(other_bits, 1u64)
          }
          h = h + 1
        }
        if !found {
          ret false
        }
        bits = bits & wrapping_sub(bits, 1u64)
      }
      g = g + 1
    }
    ret true
  }
}

// A place in a map's table: the value when the key is present, or the
// map and key to insert into when it is not. `or_insert` is the single
// call that fills an absent key.
pub enum Entry<K, V, A: Allocator = Global> {
  Occupied(&mut V),
  Vacant(&mut HashMap<K, V, A>, K),
}

impl<K: Hash + Eq, V, A: Allocator> Entry<K, V, A> {
  // The value the entry names, inserting `default` first when the key
  // was absent.
  pub fn or_insert(self: Entry<K, V>, default: V) -> &mut V {
    match self {
      Entry::Occupied(v) => ret v,
      Entry::Vacant(map, key) => ret map.get_or_insert(key, default),
    }
  }
}

// Tests for the table: one entry per property `HashMap` promises.
#[when(testing)] {
  #[test]
  fn new_map_is_empty() {
    m := HashMap::<i32, i32>::new()
    assert(m.is_empty(), "a map that was never inserted into holds nothing")
    assert(m.len() == 0, "a map that was never inserted into is of length zero")
    assert(m.get(&0).is_none(), "an empty table has no key to find")
  }

  #[test]
  fn capacity_counts_entries_not_slots() {
    m := HashMap::<i32, i32>::new()
    assert(m.capacity() == 0, "an empty table holds no entries")
    reserved := HashMap::<i32, i32>::with_capacity(14)
    assert(reserved.capacity() == 14, "fourteen reserved entries fit without a rehash")
    tiny := HashMap::<i32, i32>::with_capacity(2)
    assert(tiny.capacity() == 7, "one group is the smallest table a map can take")
  }

  #[test]
  fn insert_new_key_get_returns_value() {
    mut m := HashMap::<i32, i32>::new()
    first := m.insert(0, 1)
    assert(first.is_none(), "the key was not there before")
    assert(m.len() == 1, "the insert added one entry")
    assert(value_at(&m, 0) == 1, "the entry holds the value it was given")
  }

  #[test]
  fn insert_existing_key_replaces_value() {
    mut m := HashMap::<i32, i32>::new()
    _ := m.insert(0, 1)
    replaced := m.insert(0, 2)
    assert(
      replaced.or_panic("the key was there") == 1,
      "the insert hands back what it replaced",
    )
    assert(m.len() == 1, "replacing a key does not add an entry")
    assert(value_at(&m, 0) == 2, "the entry holds the newer value")
  }

  #[test]
  fn get_absent_key_is_none() {
    mut m := HashMap::<i32, i32>::new()
    _ := m.insert(0, 1)
    assert(m.get(&9).is_none(), "the table holds a different key")
    assert(m.len() == 1, "a failed lookup changes nothing")
  }

  #[test]
  fn remove_present_key_returns_value() {
    mut m := HashMap::<i32, i32>::new()
    _ := m.insert(0, 1)
    _ := m.insert(1, 2)
    gone := m.remove(&0)
    assert(
      gone.or_panic("the key was there") == 1,
      "the removed entry's value comes back",
    )
    assert(m.len() == 1, "the removal shortens the map")
    assert(m.get(&0).is_none(), "the removed key reads as absent")
    assert(value_at(&m, 1) == 2, "the other entry is untouched")
  }

  #[test]
  fn remove_absent_key_reports_none() {
    mut m := HashMap::<i32, i32>::new()
    _ := m.insert(0, 1)
    assert(m.remove(&9).is_none(), "a key the map does not hold comes back empty-handed")
    assert(m.len() == 1, "the failed removal keeps the length")
  }

  #[test]
  fn clear_drops_entries_keeps_room() {
    mut m := HashMap::<i32, i32>::with_capacity(8)
    _ := m.insert(0, 1)
    _ := m.insert(1, 2)
    reserved := m.capacity()
    m.clear()
    assert(m.is_empty(), "clearing leaves no entry")
    assert(m.capacity() == reserved, "the room reserved before the clear is kept")
    assert(m.get(&0).is_none(), "a cleared key reads as absent")
    _ := m.insert(2, 3)
    assert(value_at(&m, 2) == 3, "the cleared table takes a new key")
  }

  #[test]
  fn owned_string_keys_hash_and_compare() {
    mut m := HashMap::<String, i32>::new()
    _ := m.insert(String::from("alpha"), 1)
    _ := m.insert(String::from("beta"), 2)
    assert(value_at_str(&m, String::from("alpha")) == 1, "a string key is found by its bytes")
    assert(m.get(&String::from("gamma")).is_none(), "a different string is absent")
    assert(m.len() == 2, "two distinct strings are two entries")
  }

  #[test]
  fn keys_found_after_growth() {
    mut m := HashMap::<i32, i32>::new()
    _ := m.insert(0, 0)
    first_cap := m.capacity()
    mut i := 1
    while i < 40 {
      _ := m.insert(i, i)
      i = i + 1
    }
    assert(m.capacity() > first_cap, "the inserts outgrew the room the table started with")
    assert(m.len() == 40, "forty inserts are forty entries")
    mut j := 0
    while j < 40 {
      assert(value_at(&m, j) == j, "a key inserted before a growth is still found")
      j = j + 1
    }
  }

  #[test]
  fn iteration_visits_entries_once() {
    mut m := HashMap::<i32, i32>::new()
    mut i := 0
    while i < 40 {
      _ := m.insert(i, i)
      i = i + 1
    }
    mut seen := 0
    mut total := 0
    for (_, v) in m.iter() {
      total = total + *v
      seen = seen + 1
    }
    assert(seen == 40, "the cursor yields one item per entry")
    assert(total == 780, "each value is yielded exactly once")
  }

  #[test]
  fn into_iter_yields_all_entries() {
    mut m := HashMap::<i32, i32>::new()
    _ := m.insert(0, 1)
    _ := m.insert(1, 2)
    mut seen := 0
    mut total := 0
    for (_, v) in m.into_iter() {
      seen = seen + 1
      total = total + v
    }
    assert(seen == 2, "the consuming cursor yields one item per entry")
    assert(total == 3, "the values come back with their keys")
  }

  #[test]
  fn partly_taken_cursor_ends_untaken_entries() {
    mut m := HashMap::<i32, Box<i32>>::new()
    mut i := 0
    while i < 12 {
      _ := m.insert(i, Box::<i32>::new(i))
      i = i + 1
    }
    mut c := m.into_iter()
    _ := c.next()
  }

  #[test]
  fn key_reinserted_after_remove_is_found() {
    mut m := HashMap::<i32, i32>::new()
    _ := m.insert(0, 1)
    _ := m.insert(1, 2)
    _ := m.remove(&0)
    _ := m.insert(2, 3)
    assert(value_at(&m, 2) == 3, "the slot a removal freed takes a new key")
    assert(value_at(&m, 1) == 2, "a key past the freed slot is still found")
    assert(m.len() == 2, "one removal and one insert cancel out")
  }

  // A group whose slots were all spoken for leaves a removed byte on
  // removal, and a later insert takes that byte back.
  #[test]
  fn freed_slot_in_full_group_stays_transparent() {
    mut m := HashMap::<i32, i32>::with_capacity(14)
    assert(m.capacity() == 14, "fourteen reserved entries round to sixteen slots")
    // Two groups: gather eight keys for the first one.
    mut picked := 0
    mut k := 0
    while picked < 8 {
      if group_of(k, 2) == group_of(0, 2) {
        _ := m.insert(k, k)
        picked = picked + 1
      }
      k = k + 1
    }
    // The group is full now, so removing one leaves a removed byte
    // rather than an empty slot.
    _ := m.remove(&group_of_zero_key(&m, 2))
    mut probe := k
    while probe < k + 64 {
      if group_of(probe, 2) == group_of(0, 2) {
        _ := m.insert(probe, probe)
      }
      probe = probe + 1
    }
    mut check := 0
    while check < probe {
      key := check
      if m.contains(&key) {
        assert(value_at(&m, check) == check, "every live key keeps its value")
      }
      check = check + 1
    }
  }

  #[test]
  fn removals_keep_remaining_keys() {
    mut m := HashMap::<i32, i32>::new()
    mut i := 0
    while i < 30 {
      _ := m.insert(i, i)
      i = i + 1
    }
    mut gone := 0
    while gone < 30 {
      key := gone
      _ := m.remove(&key)
      gone = gone + 3
    }
    mut fresh := 0
    while fresh < 30 {
      _ := m.insert(30 + fresh, fresh)
      fresh = fresh + 1
    }
    assert(m.len() == 50, "twenty survivors plus thirty new keys")
    mut j := 0
    while j < 30 {
      key := j
      if j % 3 == 0 {
        assert(m.get(&key).is_none(), "a removed key stays removed")
      } else {
        assert(value_at(&m, j) == j, "a survivor is still found with its value")
      }
      j = j + 1
    }
    mut t := 0
    while t < 30 {
      assert(value_at(&m, 30 + t) == t, "a key inserted after the removals is found")
      t = t + 1
    }
  }

  #[test]
  fn get_mut_write_reads_back() {
    mut m := HashMap::<i32, i32>::new()
    _ := m.insert(0, 1)
    slot := m.get_mut(&0).or_panic("the key is there")
    *slot = 7
    assert(value_at(&m, 0) == 7, "the write lands in the entry")
  }

  #[test]
  fn index_reads_and_writes_by_digest() {
    mut m := HashMap::<i32, i32>::new()
    _ := m.insert(5, 1)
    assert(m[5] == 1, "the index reads the entry the digest finds")
    m[5] = 9
    assert(value_at(&m, 5) == 9, "the index writes the entry the digest finds")
  }

  #[test]
  fn get_or_insert_keeps_existing_value() {
    mut m := HashMap::<i32, i32>::new()
    _ := m.insert(0, 1)
    slot := m.get_or_insert(0, 2)
    kept := *slot
    assert(kept == 1, "a key already present keeps the value it had")
    assert(m.len() == 1, "the call adds nothing for a key that is there")
  }

  #[test]
  fn get_or_insert_fills_absent_key() {
    mut m := HashMap::<i32, i32>::new()
    slot := m.get_or_insert(0, 2)
    got := *slot
    assert(got == 2, "the entry holds the default the call was given")
    assert(value_at(&m, 0) == 2, "the inserted key is there afterwards")
    assert(m.len() == 1, "the call inserts one entry")
  }

  #[test]
  fn get_or_insert_with_builds_default_on_miss() {
    mut m := HashMap::<i32, i32>::new()
    _ := m.insert(0, 1)
    mut built := 0
    slot := m.get_or_insert_with(0, [&mut built]() -> make_counting(&mut built))
    assert(*slot == 1, "the key was already there")
    assert(built == 0, "the default was never built")
    other := m.get_or_insert_with(1, [&mut built]() -> make_counting(&mut built))
    assert(*other == 1, "the default came back from the closure")
    assert(built == 1, "the miss built one default")
  }

  #[test]
  fn entry_or_insert_fills_vacant_key() {
    mut m := HashMap::<i32, i32>::new()
    _ := m.insert(0, 1)
    occupied := m.entry(0).or_insert(2)
    kept := *occupied
    assert(kept == 1, "the occupied entry keeps its value")
    vacant := m.entry(1).or_insert(3)
    filled := *vacant
    assert(filled == 3, "the vacant entry takes the default")
    assert(m.len() == 2, "the second call adds an entry")
  }

  #[test]
  fn maps_with_same_entries_compare_equal() {
    mut a := HashMap::<i32, i32>::new()
    _ := a.insert(0, 1)
    _ := a.insert(1, 2)
    mut b := HashMap::<i32, i32>::new()
    _ := b.insert(1, 2)
    _ := b.insert(0, 1)
    assert(a == b, "insertion order does not matter")
    _ := b.insert(2, 3)
    assert(!(a == b), "an extra key makes the maps differ")
  }

  #[test]
  fn unit_values_survive_growth() {
    mut m := HashMap::<String, ()>::new()
    _ := m.insert(String::from("a"), ())
    mut i := 0
    while i < 40 {
      _ := m.insert(String::from("filler"), ())
      i = i + 1
    }
    assert(m.len() == 2, "repeated inserts of one key keep one entry")
    assert(unit_key_present(&m), "the first key survived the growths")
    mut seen := 0
    for (_, v) in m.iter() {
      _ := *v
      seen = seen + 1
    }
    assert(seen == 2, "the cursor yields one item per entry")
    assert(unit_key_removed(&mut m), "the unit value comes back on removal")
  }

  fn unit_key_present(m: &HashMap<String, ()>) -> bool {
    ret m.get(&String::from("a")).is_some()
  }

  fn unit_key_removed(m: &mut HashMap<String, ()>) -> bool {
    ret m.remove(&String::from("a")).is_some()
  }

  fn assert(ok: bool, what: str) {
    if !ok {
      panic(what)
    }
  }

  // The group a digest opens in a table of `groups` groups.
  fn group_of(key: i32, groups: usize) -> usize {
    ret ((key.hash().bits() >> 7u64) as usize) & (groups - 1)
  }

  // A key of the map's full group, to remove.
  fn group_of_zero_key(m: &HashMap<i32, i32>, groups: usize) -> i32 {
    mut k := 0
    loop {
      if m.contains(&k) && group_of(k, groups) == group_of(0, groups) {
        ret k
      }
      k = k + 1
    }
  }

  fn make_counting(built: &mut i32) -> i32 {
    *built = *built + 1
    ret 1
  }

  fn value_at(m: &HashMap<i32, i32>, key: i32) -> i32 {
    ret *m.get(&key).or_panic("no entry for the key")
  }

  fn value_at_str(m: &HashMap<String, i32>, key: String) -> i32 {
    ret *m.get(&key).or_panic("no entry for the key")
  }
}
