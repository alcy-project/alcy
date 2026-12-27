// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// `alcy/std/text`: an owned string.

// A growable sequence of bytes, owning the block it reads through and
// the allocator that block came from. The shape mirrors `Vec<u8>`:
// `buf` is uninitialized storage, `len` counts the initialized prefix,
// and `cap` counts the reserved room. Pushing past capacity
// reallocates, so a `str` view into the buffer is a loan of the string
// like any `&T` into a `Vec<T>` is. The block is the allocator's
// handle and moves into `deallocate`; `buf`, the element view, is what
// the byte accessors borrow through.
pub struct String<A: Allocator = Global> {
  block: Block,
  buf: &mut MaybeUninit<u8>,
  len: usize,
  cap: usize,
  alloc: A,
}

// Why a byte edit refused: the position is past the length (the
// requested position and the length ride along), or it splits a
// scalar.
pub enum TextEditError {
  BeyondEnd(usize, usize),
  NotCharBoundary(usize),
}

impl<A: Allocator> String<A> {
  // A new string over the allocator it is given. The block starts
  // empty, which is the container's "no room yet" the spec grants for
  // size zero.
  pub fn new_in(alloc: A) -> String<A> {
    block := match alloc.allocate(Layout::new(0, 1)) {
      Result::Ok(block) => block,
      Result::Err(_) => handle_alloc_error(),
    }
    buf := unsafe { &mut *(slice_ptr_mut(block.mem) as *mut MaybeUninit<u8>) }
    ret String {
      block: block,
      buf: buf,
      len: 0,
      cap: 0,
      alloc: alloc,
    }
  }

  // A new string over the default allocator, which the omitted
  // argument names: the spelling a call site reads without an
  // allocator in hand. The result is the concrete instantiation the
  // default spells, whatever `A` the receiver's own block came from.
  pub fn new() -> String<Global> {
    ret String::<Global>::new_in(Global {})
  }

  // Reserves room for `n` bytes over the default allocator, without
  // changing the length.
  pub fn with_capacity(n: usize) -> String<Global> {
    ret String::<Global>::with_capacity_in(n, Global {})
  }

  // A new string holding a copy of `text`, over the default allocator.
  pub fn from(text: str) -> String<Global> {
    mut s := String::<Global>::with_capacity(str_len(text))
    s.push_str(text)
    ret s
  }

  // A new string holding a copy of the bytes in `bytes`, or the
  // first offset that did not decode. The bytes are checked like any
  // bytes that cross into the type.
  pub fn try_from_slice(bytes: &[u8]) -> Result<String<Global>, Utf8Error> {
    match from_utf8(bytes) {
      Result::Ok(text) => {
        ret Result::Ok(String::from(text))
      }
      Result::Err(e) => {
        ret Result::Err(e)
      }
    }
  }

  // A new string holding a copy of the bytes in `bytes`, or `None`
  // when they spell no scalars. The failure's offset is dropped;
  // `try_from_slice` keeps it.
  pub fn from_slice(bytes: &[u8]) -> Option<String<Global>> {
    match String::try_from_slice(bytes) {
      Result::Ok(text) => {
        ret Option::Some(text)
      }
      Result::Err(_) => {
        ret Option::None
      }
    }
  }

  // Reserves room for `n` bytes over the allocator it is given,
  // without changing the length.
  pub fn with_capacity_in(n: usize, alloc: A) -> String<A> {
    block := match alloc.allocate(Layout::new(n, 1)) {
      Result::Ok(block) => block,
      Result::Err(_) => handle_alloc_error(),
    }
    buf := unsafe { &mut *(slice_ptr_mut(block.mem) as *mut MaybeUninit<u8>) }
    ret String {
      block: block,
      buf: buf,
      len: 0,
      cap: n,
      alloc: alloc,
    }
  }

  // The number of bytes.
  pub fn len_bytes(self: &Self) -> usize {
    ret self.len
  }

  // A new string with `A`-`Z` folded to lower case; other bytes copy.
  pub fn to_ascii_lowercase(self: &Self) -> String {
    mut out := String::<Global>::with_capacity(self.len)
    s := self.as_str()
    mut i := 0 as usize
    while i < str_len(s) {
      b := str_byte(s, i)
      if b >= 0x41u8 && b <= 0x5au8 {
        out.push_byte_unchecked(b + 0x20u8)
      } else {
        out.push_byte_unchecked(b)
      }
      i = i + 1
    }
    ret out
  }

  // A new string with `a`-`z` folded to upper case; other bytes copy.
  pub fn to_ascii_uppercase(self: &Self) -> String {
    mut out := String::<Global>::with_capacity(self.len)
    s := self.as_str()
    mut i := 0 as usize
    while i < str_len(s) {
      b := str_byte(s, i)
      if b >= 0x61u8 && b <= 0x7au8 {
        out.push_byte_unchecked(b - 0x20u8)
      } else {
        out.push_byte_unchecked(b)
      }
      i = i + 1
    }
    ret out
  }

  // This string in Normalization Form C (UAX #15). The bytes are
  // decomposed, canonically reordered, and recomposed; see
  // `alcy/std/unicode` for the verdicts.
  pub fn nfc(self: &Self) -> String {
    ret normalize_string(self.as_str(), false, false)
  }

  // This string in Normalization Form D.
  pub fn nfd(self: &Self) -> String {
    ret normalize_string(self.as_str(), true, false)
  }

  // This string in Normalization Form KC (compatibility composition).
  pub fn nfkc(self: &Self) -> String {
    ret normalize_string(self.as_str(), false, true)
  }

  // This string in Normalization Form KD (compatibility decomposition).
  pub fn nfkd(self: &Self) -> String {
    ret normalize_string(self.as_str(), true, true)
  }

  // Moves the bytes of `other` on, ending `other`. The bytes are
  // copied; the source buffer ends here.
  pub fn extend(mut self: &mut Self, other: String) {
    self.push_str(other.as_str())
  }

  // A new string with every non-overlapping occurrence of `from`
  // replaced by `to`. An empty `from` would never advance, so it
  // answers a copy.
  pub fn replace(self: &Self, from: str, to: str) -> String {
    if str_len(from) == 0 {
      mut copy := String::<Global>::with_capacity(self.len)
      copy.push_str(self.as_str())
      ret copy
    }
    mut out := String::<Global>::new()
    mut rest := self.as_str()
    loop {
      match rest.find(from) {
        Option::Some(i) => {
          out.push_str(str_slice(rest, 0, i))
          out.push_str(to)
          rest = str_slice(rest, i + str_len(from), str_len(rest))
        }
        Option::None => {
          out.push_str(rest)
          ret out
        }
      }
    }
  }

  // A new string that repeats these bytes `n` times. A zero `n` — or
  // an empty string — is empty.
  pub fn repeat(self: &Self, n: usize) -> String {
    if n == 0 || self.len == 0 {
      ret String::<Global>::new()
    }
    if n > usize::MAX / self.len {
      panic("capacity overflow")
    }
    mut out := String::<Global>::with_capacity(self.len * n)
    mut k := 0 as usize
    while k < n {
      out.push_str(self.as_str())
      k = k + 1
    }
    ret out
  }

  // Keeps the first `n` bytes, dropping the rest. A byte has no
  // destructor, so the length is the only thing to change. `n` is a
  // byte length and must land on a scalar boundary; anything else is
  // refused and the string stays as it was.
  pub fn truncate(mut self: &mut Self, n: usize) -> Result<(), TextEditError> {
    if n > self.len {
      ret Result::Err(TextEditError::BeyondEnd(n, self.len))
    }
    if n != self.len && !self.as_str().is_char_boundary(n) {
      ret Result::Err(TextEditError::NotCharBoundary(n))
    }
    self.len = n
    ret Result::Ok(())
  }

  pub fn capacity(self: &Self) -> usize {
    ret self.cap
  }

  pub fn is_empty(self: &Self) -> bool {
    ret self.len == 0
  }

  // Internal byte append for callers that have already established
  // that the byte keeps the buffer well-formed. A public append of an
  // arbitrary byte would let a `String` hold an ill-formed sequence.
  fn push_byte_unchecked(mut self: &mut Self, b: u8) {
    if self.len == self.cap {
      self.grow()
    }
    unsafe { uninit_write(elem_ptr(self.buf, self.len), b) }
    self.len = self.len + 1
  }

  // Appends one ASCII scalar. A `char` is already known to be ASCII,
  // so the byte it holds can be written without another check.
  pub fn push_char(mut self: &mut Self, c: char) {
    self.push_byte_unchecked(c as u8)
  }

  // Appends every byte of `s`, growing once for the whole run.
  pub fn push_str(mut self: &mut Self, s: str) {
    n := str_len(s)
    self.reserve(n)
    mut i := 0 as usize
    while i < n {
      unsafe { uninit_write(elem_ptr(self.buf, self.len + i), str_byte(s, i)) }
      i = i + 1
    }
    self.len = self.len + n
  }

  // Inserts every byte of `s` at `at`, shifting the bytes after it up
  // by its length. `at` is a byte offset: it must fall no further
  // than the length and must land on a scalar boundary, or the edit
  // is refused and the string stays untouched.
  pub fn insert_str(mut self: &mut Self, at: usize, s: str) -> Result<(), TextEditError> {
    if at > self.len {
      ret Result::Err(TextEditError::BeyondEnd(at, self.len))
    }
    if !self.as_str().is_char_boundary(at) {
      ret Result::Err(TextEditError::NotCharBoundary(at))
    }
    n := str_len(s)
    self.reserve(n)
    // The shifted run reaches past the old length, so the bytes are
    // written through the buffer rather than through `self[i]`, which
    // stops at the length.
    mut i := self.len
    while i > at {
      unsafe { uninit_write(elem_ptr(self.buf, i + n - 1), self[i - 1]) }
      i = i - 1
    }
    mut k := 0 as usize
    while k < n {
      unsafe { uninit_write(elem_ptr(self.buf, at + k), str_byte(s, k)) }
      k = k + 1
    }
    self.len = self.len + n
    ret Result::Ok(())
  }

  // Reserves room for `extra` more bytes.
  pub fn reserve(mut self: &mut Self, extra: usize) {
    // The sum is formed in the wrapping form so a request past the
    // largest `usize` reaches the refusal below, rather than aborting
    // on the checked addition that computes it.
    needed := wrapping_add(self.len, extra)
    if needed < self.len {
      panic("capacity overflow")
    }
    if needed <= self.cap {
      ret
    }
    mut next := doubled_capacity(self.cap)
    if next < needed {
      next = needed
    }
    old_layout := Layout::new(self.cap, 1)
    fresh := match self.alloc.allocate(Layout::new(next, 1)) {
      Result::Ok(block) => block,
      Result::Err(_) => handle_alloc_error(),
    }
    unsafe {
      memcopy_bytes(
        slice_ptr_mut(fresh.mem) as *mut u8,
        slice_ptr(self.block.mem) as *u8,
        self.len,
      )
    }
    old := replace(&mut self.block, fresh)
    self.buf = unsafe { &mut *(slice_ptr_mut(self.block.mem) as *mut MaybeUninit<u8>) }
    self.cap = next
    unsafe { self.alloc.deallocate(old, old_layout) }
  }

  // Moves to a block twice the room, or to a first block of four. The
  // initialized prefix crosses as one byte copy.
  fn grow(mut self: &mut Self) {
    mut next := doubled_capacity(self.cap)
    if self.cap == 0 {
      next = 4
    }
    old_layout := Layout::new(self.cap, 1)
    fresh := match self.alloc.allocate(Layout::new(next, 1)) {
      Result::Ok(block) => block,
      Result::Err(_) => handle_alloc_error(),
    }
    unsafe {
      memcopy_bytes(
        slice_ptr_mut(fresh.mem) as *mut u8,
        slice_ptr(self.block.mem) as *u8,
        self.len,
      )
    }
    old := replace(&mut self.block, fresh)
    self.buf = unsafe { &mut *(slice_ptr_mut(self.block.mem) as *mut MaybeUninit<u8>) }
    self.cap = next
    unsafe { self.alloc.deallocate(old, old_layout) }
  }

  pub fn as_str(self: &Self) -> str {
    ret unsafe { str_from_parts(uninit_ref(elem_ref(self.buf, 0)), self.len) }
  }

  pub fn bytes(self: &Self) -> StrIter {
    ret self.as_str().bytes()
  }

  // The byte at `at`; `at` must be below the length.
  pub fn byte(self: &Self, at: usize) -> u8 {
    ret self.as_str().byte(at)
  }

  // The view over the bytes in `[start, end)`, or `None` when a bound
  // is out of range or cuts a scalar.
  pub fn byte_slice(self: &Self, start: usize, end: usize) -> Option<str> {
    ret self.as_str().byte_slice(start, end)
  }

  pub fn as_bytes(self: &Self) -> &[u8] {
    ret unsafe { slice_from_parts(uninit_ref(elem_ref(self.buf, 0)), self.len) }
  }

  // The unused bytes after the length, for a call that fills them — a
  // reader over a descriptor, say. They are uninitialized until
  // written. The caller must keep the bytes in
  // scalar order: the ones below the length stay the text they were,
  // and the ones past it are undefined until `set_len` records them,
  // so a write that crosses a scalar straddle leaves a binary blob
  // this type must not hold. The length is not changed; `set_len`
  // records how many were written.
  pub unsafe fn spare_capacity_mut(mut self: &mut Self) -> &mut [MaybeUninit<u8>] {
    ret unsafe { slice_from_parts_mut(elem_ptr(self.buf, self.len), self.cap - self.len) }
  }

  // Records `n` written bytes. `n` must not pass the capacity; the
  // bytes below it must be initialized, and must spell scalars from
  // zero — a caller whose bytes cross from somewhere outside the type
  // validates them first.
  pub unsafe fn set_len(mut self: &mut Self, n: usize) {
    self.len = n
  }

  // The bytes as an exclusive view over the current length. Growing
  // while it is live reallocates under it, so the checker reports the
  // conflict. The caller keeps the bytes in scalar order; a write that
  // rewrites the middle of the text must keep it well-formed.
  pub unsafe fn as_mut_slice(mut self: &mut Self) -> &mut [u8] {
    ret unsafe { slice_from_parts_mut(uninit_assume(elem_ptr(self.buf, 0)), self.len) }
  }

  // The byte-level predicates, so a `String` reads like the `str`
  // view it hands out.
  pub fn starts_with(self: &Self, prefix: str) -> bool {
    ret self.as_str().starts_with(prefix)
  }

  pub fn ends_with(self: &Self, suffix: str) -> bool {
    ret self.as_str().ends_with(suffix)
  }

  pub fn contains(self: &Self, needle: str) -> bool {
    ret self.as_str().contains(needle)
  }

  pub fn strip_prefix(self: &Self, prefix: str) -> Option<str> {
    ret self.as_str().strip_prefix(prefix)
  }

  pub fn trim_start_matches(self: &Self, pat: str) -> str {
    ret self.as_str().trim_start_matches(pat)
  }

  pub fn trim_end_matches(self: &Self, pat: str) -> str {
    ret self.as_str().trim_end_matches(pat)
  }

  pub fn count(self: &Self, needle: str) -> usize {
    ret self.as_str().count(needle)
  }

  // The number of scalar values, counting an ill-formed subsequence as
  // one replacement unit; see `str::count_chars`.
  pub fn count_chars(self: &Self) -> usize {
    ret self.as_str().count_chars()
  }

  pub fn lines(self: &Self) -> LinesIter {
    ret self.as_str().lines()
  }

  pub fn split_at(self: &Self, at: usize) -> Option<(str, str)> {
    ret self.as_str().split_at(at)
  }

  pub fn is_ascii(self: &Self) -> bool {
    ret self.as_str().is_ascii()
  }

  // The value read from the string's text, or why it did not read;
  // the capability is the type's.
  pub fn parse<T: Parse>(self: &Self) -> Result<T, ParseError> {
    ret T::parse(self.as_str())
  }

  pub fn split_whitespace(self: &Self) -> SplitWhitespace {
    ret self.as_str().split_whitespace()
  }

  pub fn strip_suffix(self: &Self, suffix: str) -> Option<str> {
    ret self.as_str().strip_suffix(suffix)
  }

  pub fn find(self: &Self, needle: str) -> Option<usize> {
    ret self.as_str().find(needle)
  }

  pub fn find_byte(self: &Self, b: u8) -> Option<usize> {
    ret self.as_str().find_byte(b)
  }

  pub fn rfind_byte(self: &Self, b: u8) -> Option<usize> {
    ret self.as_str().rfind_byte(b)
  }

  pub fn count_byte(self: &Self, b: u8) -> usize {
    ret self.as_str().count_byte(b)
  }

  // The trims answer a `str` view, so they borrow the buffer rather
  // than allocate.
  pub fn trim(self: &Self) -> str {
    ret self.as_str().trim()
  }

  pub fn trim_start(self: &Self) -> str {
    ret self.as_str().trim_start()
  }

  pub fn trim_end(self: &Self) -> str {
    ret self.as_str().trim_end()
  }

  pub fn split(self: &Self, delim: str) -> SplitIter {
    ret self.as_str().split(delim)
  }

  pub fn split_once(self: &Self, delim: str) -> Option<(str, str)> {
    ret self.as_str().split_once(delim)
  }

  pub fn eq_ignore_ascii_case(self: &Self, other: str) -> bool {
    ret self.as_str().eq_ignore_ascii_case(other)
  }

  pub fn rfind(self: &Self, needle: str) -> Option<usize> {
    ret self.as_str().rfind(needle)
  }

  // Forgets every byte, keeping the room already reserved.
  pub fn clear(mut self: &mut Self) {
    self.len = 0
  }

  pub fn drop(self: String<A>) {
    unsafe { self.alloc.deallocate(self.block, Layout::new(self.cap, 1)) }
  }
}

// `s[i]` reads a byte and `s[i] = b` writes one, panicking past the
// end the way array indexing does.
impl<A: Allocator> Index < usize, u8 > for String<A> {
  fn index(self: &Self, i: usize) -> &u8 {
    if i >= self.len {
      panic("String index out of bounds")
    }
    ret unsafe { uninit_ref(elem_ref(self.buf, i)) }
  }
}

impl<A: Allocator> PartialOrd for String<A> {
  fn partial_cmp(self: &Self, other: &Self) -> Option<Ordering> {
    ret self.as_str().partial_cmp(&other.as_str())
  }
}

impl<A: Allocator> Ord for String<A> {
  fn cmp(self: &Self, other: &Self) -> Ordering {
    ret self.as_str().cmp(&other.as_str())
  }
}

impl<A: Allocator> PartialEq for String<A> {
  fn eq(self: &Self, other: &Self) -> bool {
    if self.len_bytes() != other.len_bytes() {
      ret false
    }
    mut i := 0 as usize
    while i < self.len_bytes() {
      if self[i] != other[i] {
        ret false
      }
      i = i + 1
    }
    ret true
  }
}

// Byte equality is reflexive, so `String` is `Eq`.
impl<A: Allocator> Eq for String<A> {
}

// A view can build a replacement too, so a reader need not own the
// source first.
impl str {
  // A new string with `A`-`Z` folded to lower case; other bytes copy.
  pub fn to_ascii_lowercase(self: str) -> String {
    mut out := String::<Global>::with_capacity(str_len(self))
    mut i := 0 as usize
    while i < str_len(self) {
      mut b := str_byte(self, i)
      if b >= 0x41u8 && b <= 0x5au8 {
        b = b + 0x20u8
      }
      out.push_byte_unchecked(b)
      i = i + 1
    }
    ret out
  }

  // A new string with `a`-`z` folded to upper case; other bytes copy.
  pub fn to_ascii_uppercase(self: str) -> String {
    mut out := String::<Global>::with_capacity(str_len(self))
    mut i := 0 as usize
    while i < str_len(self) {
      mut b := str_byte(self, i)
      if b >= 0x61u8 && b <= 0x7au8 {
        b = b - 0x20u8
      }
      out.push_byte_unchecked(b)
      i = i + 1
    }
    ret out
  }

  // A new string with every non-overlapping occurrence of `from`
  // replaced by `to`. An empty pattern would never advance, so it
  // answers a copy.
  pub fn replace(self: str, from: str, to: str) -> String {
    mut out := String::<Global>::new()
    if str_len(from) == 0 {
      out.push_str(self)
      ret out
    }
    mut rest := self
    loop {
      match rest.find(from) {
        Option::Some(i) => {
          out.push_str(str_slice(rest, 0, i))
          out.push_str(to)
          rest = str_slice(rest, i + str_len(from), str_len(rest))
        }
        Option::None => {
          out.push_str(rest)
          ret out
        }
      }
    }
  }
}

// A new string that joins string elements with `sep` between each.
// An empty vector answers an empty string.
pub fn join(parts: &Vec<String>, sep: str) -> String {
  mut out := String::<Global>::new()
  mut i := 0 as usize
  while i < parts.len() {
    if i > 0 {
      out.push_str(sep)
    }
    out.push_str(parts.at(i).or_panic("the index is within the parts").as_str())
    i = i + 1
  }
  ret out
}

#[when(testing)] {
  // Construction: a string starts with no bytes, and reports them.

  #[test]
  fn new_string_is_empty() {
    s := String::<Global>::new()
    assert_count(s.len_bytes(), 0, "a new string has no bytes")
    assert(s.is_empty(), "a new string is empty")
    assert_text(s.as_str(), "", "the view over no bytes is empty text")
  }

  #[test]
  fn string_from_text_holds_source() {
    s := String::<Global>::from("héllo")
    assert_text(s.as_str(), "héllo", "the text survives the copy")
    assert_count(s.len_bytes(), 6, "the length counts bytes, not scalars")
    assert_count(s.count_chars(), 5, "five scalars were copied")
  }

  #[test]
  fn with_capacity_reserves_room() {
    s := String::<Global>::with_capacity(16)
    assert(s.capacity() >= 16, "sixteen bytes of room were reserved")
    assert_count(s.len_bytes(), 0, "reserving room writes no bytes")
    assert(s.is_empty(), "the string is empty until something is pushed")
    assert_text(s.as_str(), "", "the view over no bytes is empty text")
  }

  #[test]
  fn capacity_covers_length() {
    mut s := String::<Global>::new()
    assert(s.capacity() >= s.len_bytes(), "on an empty string")
    s.push_str("abcdefghijklmnopqrstuvwxyz")
    assert(s.capacity() >= s.len_bytes(), "after growing past the empty room")
    s.push_str("abcdefghijklmnopqrstuvwxyz")
    assert(s.capacity() >= s.len_bytes(), "after growing again")
    s.push_str("!")
    assert(s.capacity() >= s.len_bytes(), "after one more byte")
  }

  // push, push_str, and the growth path.

  #[test]
  fn push_str_appends_whole_text() {
    mut s := String::<Global>::from("wid")
    s.push_str("get")
    assert_text(s.as_str(), "widget", "the whole run lands after the last byte")
    assert_count(s.len_bytes(), 6, "three bytes were added")
  }

  #[test]
  fn push_str_empty_changes_nothing() {
    mut s := String::<Global>::from("abc")
    s.push_str("")
    assert_text(s.as_str(), "abc", "the text is untouched")
    assert_count(s.len_bytes(), 3, "the length is untouched")
  }

  #[test]
  fn piecewise_build_keeps_bytes() {
    text := "abcdefghij"
    mut s := String::<Global>::new()
    mut i := 0 as usize
    while i < str_len(text) {
      piece := str_slice(text, i, i + 1)
      s.push_str(piece)
      i = i + 1
    }
    assert_text(s.as_str(), text, "each byte landed after the previous one")
    assert_count(s.len_bytes(), 10, "ten bytes were added")
  }

  #[test]
  fn push_past_room_keeps_prefix() {
    mut s := String::<Global>::from("abc")
    s.push_str("defghijklmnopqrstuvwxyz")
    assert_text(
      s.as_str(),
      "abcdefghijklmnopqrstuvwxyz",
      "the earlier bytes survive the reallocation",
    )
    assert_count(s.len_bytes(), 26, "the run was appended whole")
  }

  #[test]
  fn reserve_keeps_text_makes_room() {
    mut s := String::<Global>::from("abc")
    s.reserve(64)
    assert(s.capacity() >= 67, "room for the length and the extra bytes")
    assert_text(s.as_str(), "abc", "reserving moves the bytes but not their text")
    assert_count(s.len_bytes(), 3, "reserving changes no length")
  }

  // insert_str at each end and in the middle.

  #[test]
  fn insert_str_at_start_prefixes() {
    mut s := String::<Global>::from("world")
    s.insert_str(0, "hello ").or_panic("the offset is a boundary")
    assert_text(s.as_str(), "hello world", "the run is now the prefix")
  }

  #[test]
  fn insert_str_between_halves() {
    mut s := String::<Global>::from("ac")
    s.insert_str(1, "b").or_panic("the offset is a boundary")
    assert_text(s.as_str(), "abc", "the halves stay on their sides of the run")
  }

  #[test]
  fn insert_str_at_end_appends() {
    mut s := String::<Global>::from("ab")
    s.insert_str(2, "cd").or_panic("the offset is a boundary")
    assert_text(s.as_str(), "abcd", "inserting at the length appends")
  }

  #[test]
  fn insert_str_into_empty_string() {
    mut s := String::<Global>::new()
    s.insert_str(0, "hi").or_panic("the offset is a boundary")
    assert_text(s.as_str(), "hi", "an empty string takes the run whole")
    assert_count(s.len_bytes(), 2, "two bytes arrived")
  }

  #[test]
  fn insert_str_into_full_buffer_shifts() {
    mut s := String::<Global>::with_capacity(2)
    s.push_str("ab")
    s.insert_str(1, "XYZ").or_panic("the offset is a boundary")
    assert_text(s.as_str(), "aXYZb", "the tail moved past the end of the old room")
    assert_count(s.len_bytes(), 5, "the length grew by the run")
  }

  #[test]
  fn insert_str_empty_changes_nothing() {
    mut s := String::<Global>::from("abc")
    s.insert_str(1, "").or_panic("the offset is a boundary")
    assert_text(s.as_str(), "abc", "an empty run moves nothing")
    assert_count(s.len_bytes(), 3, "the length is untouched")
  }

  // truncate and clear.

  #[test]
  fn truncate_keeps_first_bytes() {
    mut s := String::<Global>::from("abcdef")
    s.truncate(3).or_panic("the offset is a boundary")
    assert_text(s.as_str(), "abc", "the kept prefix is the first bytes")
    assert_count(s.len_bytes(), 3, "the length is the new one")
  }

  #[test]
  fn truncate_to_zero_empties_string() {
    mut s := String::<Global>::from("abc")
    s.truncate(0).or_panic("the offset is a boundary")
    assert(s.is_empty(), "nothing is left")
    assert_text(s.as_str(), "", "the view is empty")
  }

  #[test]
  fn truncate_to_length_changes_nothing() {
    mut s := String::<Global>::from("abc")
    s.truncate(3).or_panic("the offset is a boundary")
    assert_text(s.as_str(), "abc", "the length is already n")
    assert_count(s.len_bytes(), 3, "the length is unchanged")
  }

  #[test]
  fn truncate_past_length_answers_none() {
    mut s := String::<Global>::from("abc")
    assert(s.truncate(99).is_err(), "a longer n is refused")
    assert_text(s.as_str(), "abc", "a longer n keeps everything")
    assert_count(s.len_bytes(), 3, "the length is unchanged")
  }

  #[test]
  fn push_after_truncate_lands_at_new_end() {
    mut s := String::<Global>::from("abcd")
    s.truncate(2).or_panic("the offset is a boundary")
    s.push_str("X")
    assert_text(s.as_str(), "abX", "the byte replaced the first dropped one")
    assert_count(s.len_bytes(), 3, "the length is the truncated one plus the push")
  }

  #[test]
  fn clear_empties_string_keeps_room() {
    mut s := String::<Global>::from("a text with room")
    room := s.capacity()
    s.clear()
    assert(s.is_empty(), "clear leaves nothing")
    assert_text(s.as_str(), "", "the view is empty")
    assert(s.capacity() >= room, "the room already reserved is kept")
  }

  #[test]
  fn push_after_clear_starts_over() {
    mut s := String::<Global>::from("abc")
    s.clear()
    s.push_str("xy")
    assert_text(s.as_str(), "xy", "the pushed bytes are the whole text")
    assert_count(s.len_bytes(), 2, "the cleared length is not counted")
  }

  // The views over the buffer.

  #[test]
  fn as_bytes_holds_multibyte_bytes() {
    s := String::<Global>::from("日本")
    bytes := s.as_bytes()
    assert_count(bytes.len(), 6, "the view is as long as the byte length")
    first := bytes.at(0).or_panic("the byte is within the view")
    assert_byte(*first, 0xe6u8, "the first byte of the first scalar")
    third := bytes.at(3).or_panic("the byte is within the view")
    assert_byte(*third, 0xe6u8, "the second scalar starts at byte three")
  }

  #[test]
  fn byte_reads_text_ends() {
    s := String::<Global>::from("abc")
    assert_byte(s.byte(0), 0x61u8, "the first byte")
    assert_byte(s.byte(2), 0x63u8, "the last byte")
  }

  #[test]
  fn as_mut_slice_spans_length_bytes() {
    mut s := String::<Global>::from("abc")
    assert_count(unsafe { s.as_mut_slice().len() }, 3, "the view stops at the length")
  }

  #[test]
  fn spare_capacity_offers_room_past_length() {
    mut s := String::<Global>::with_capacity(8)
    assert_count(unsafe { s.spare_capacity_mut().len() }, 8, "a fresh buffer is all spare")
    s.push_str("abc")
    assert_count(unsafe { s.spare_capacity_mut().len() }, 5, "the used bytes are no longer spare")
  }

  #[test]
  fn byte_slice_past_end_is_none() {
    s := String::<Global>::from("abc")
    assert(s.byte_slice(1, 100).is_none(), "an end past the last byte is refused")
    match s.byte_slice(0, 2) {
      Option::Some(view) => {
        assert_text(view, "ab", "the view lands at the start")
      }
      Option::None => {
        panic("offsets 0 and 2 are boundaries")
      }
    }
  }

  // Comparison.

  #[test]
  fn equal_text_compares_equal() {
    a := String::<Global>::from("abc")
    b := String::<Global>::from("abc")
    assert(a == b, "the same bytes read as equal")
  }

  #[test]
  fn different_lengths_compare_unequal() {
    a := String::<Global>::from("abc")
    b := String::<Global>::from("abcd")
    assert(a != b, "a longer string is not equal")
  }

  #[test]
  fn differing_last_byte_compares_unequal() {
    a := String::<Global>::from("abd")
    b := String::<Global>::from("abc")
    assert(a != b, "the comparison reaches the last byte")
  }

  #[test]
  fn ordering_follows_bytes() {
    a := String::<Global>::from("abc")
    b := String::<Global>::from("abd")
    assert(a.cmp(&b).is_lt(), "the first differing byte decides")
    assert(a.cmp(&a).is_eq(), "a string compares equal to itself")
  }

  #[test]
  fn prefix_sorts_before_longer_text() {
    a := String::<Global>::from("ab")
    b := String::<Global>::from("abc")
    assert(a.cmp(&b).is_lt(), "the shorter text is the smaller one")
  }

  // ASCII case folding.

  #[test]
  fn to_ascii_lowercase_folds_uppercase_letters() {
    s := String::<Global>::from("AbC")
    assert_text(s.to_ascii_lowercase().as_str(), "abc", "every uppercase letter was folded")
    assert_text(s.as_str(), "AbC", "the source is unchanged")
  }

  #[test]
  fn to_ascii_uppercase_folds_lowercase_letters() {
    s := String::<Global>::from("aBc")
    assert_text(s.to_ascii_uppercase().as_str(), "ABC", "every lowercase letter was folded")
  }

  #[test]
  fn to_ascii_lowercase_leaves_non_ascii_alone() {
    s := String::<Global>::from("É")
    assert_text(
      s.to_ascii_lowercase().as_str(),
      "É",
      "a two-byte scalar has no ascii case to fold",
    )
  }

  #[test]
  fn to_ascii_lowercase_copies_remaining_bytes() {
    s := String::<Global>::from("Hi 42! Å")
    assert_text(
      s.to_ascii_lowercase().as_str(),
      "hi 42! Å",
      "digits, blanks, and punctuation copy unchanged",
    )
  }

  #[test]
  fn text_view_folds_case_without_owned_source() {
    assert_text("AbC".to_ascii_lowercase().as_str(), "abc", "a str view folds the same way")
  }

  // replace, repeat, retain, extend.

  #[test]
  fn replace_substitutes_all_occurrences() {
    s := String::<Global>::from("a-b-c")
    assert_text(s.replace("-", "+").as_str(), "a+b+c", "each occurrence was replaced")
  }

  #[test]
  fn replace_disjoint_occurrences() {
    s := String::<Global>::from("aaa")
    assert_text(s.replace("aa", "bb").as_str(), "bba", "the first match takes both bytes")
  }

  #[test]
  fn replace_empty_pattern_copies_text() {
    s := String::<Global>::from("abc")
    assert_text(s.replace("", "-").as_str(), "abc", "an empty pattern has no occurrence to replace")
  }

  #[test]
  fn replace_missing_pattern_copies_text() {
    s := String::<Global>::from("abc")
    assert_text(s.replace("zz", "-").as_str(), "abc", "nothing occurred, so nothing changed")
  }

  #[test]
  fn replace_empty_replacement_deletes() {
    s := String::<Global>::from("abc")
    assert_text(s.replace("b", "").as_str(), "ac", "the neighbours close up")
  }

  #[test]
  fn repeat_zero_times_is_empty() {
    s := String::<Global>::from("ab")
    assert(s.repeat(0).is_empty(), "no repetition leaves nothing")
  }

  #[test]
  fn repeat_empty_text_any_count_is_empty() {
    s := String::<Global>::new()
    assert(s.repeat(usize::MAX).is_empty(), "an empty text stays empty however often it repeats")
  }

  #[test]
  fn repeat_once_copies_text() {
    s := String::<Global>::from("ab")
    assert_text(s.repeat(1).as_str(), "ab", "one repetition is the text itself")
  }

  #[test]
  fn repeat_three_times_repeats_text() {
    s := String::<Global>::from("ab")
    assert_text(s.repeat(3).as_str(), "ababab", "each repetition follows the previous one")
  }

  #[test]
  fn extend_appends_another_string() {
    mut s := String::<Global>::from("ab")
    s.extend(String::<Global>::from("cd"))
    assert_text(s.as_str(), "abcd", "the other string's bytes follow")
    assert_count(s.len_bytes(), 4, "both lengths were counted")
  }

  // join

  #[test]
  fn join_no_parts_is_empty() {
    parts := Vec::<String>::new()
    assert(join(&parts, "-").is_empty(), "no parts means no text")
  }

  #[test]
  fn join_puts_separator_between_parts() {
    mut parts := Vec::<String>::new()
    parts.push(String::<Global>::from("a"))
    parts.push(String::<Global>::from("bb"))
    parts.push(String::<Global>::from("ccc"))
    assert_text(join(&parts, ", ").as_str(), "a, bb, ccc", "the separator sits only between parts")
  }

  #[test]
  fn join_one_part_has_no_separator() {
    mut parts := Vec::<String>::new()
    parts.push(String::<Global>::from("x"))
    assert_text(join(&parts, "-").as_str(), "x", "a single part has no neighbour")
  }

  // from_slice

  #[test]
  fn from_slice_holds_given_bytes() {
    source := String::<Global>::from("abc")
    match String::from_slice(source.as_bytes()) {
      Option::Some(copy) => {
        assert_text(copy.as_str(), "abc", "each byte was copied")
        assert_count(copy.len_bytes(), 3, "the length is the byte count")
      }
      Option::None => {
        panic("UTF-8 bytes are well-formed")
      }
    }
  }

  #[test]
  fn from_slice_empty_is_empty() {
    source := String::<Global>::new()
    match String::from_slice(source.as_bytes()) {
      Option::Some(copy) => {
        assert(copy.is_empty(), "an empty slice builds an empty string")
      }
      Option::None => {
        panic("no bytes decode")
      }
    }
  }

  // The view the accessors hand out is the whole text, in bytes.

  #[test]
  fn find_answers_byte_offset() {
    s := String::<Global>::from("héllo")
    at := s.find("llo").or_panic("the needle is in the text")
    assert_count(at, 3, "the offset counts bytes")
  }

  #[test]
  fn find_missing_needle_answers_none() {
    s := String::<Global>::from("abc")
    assert(s.find("zz").is_none(), "an absent needle has no offset")
  }

  #[test]
  fn trim_answers_view_without_touching() {
    s := String::<Global>::from("  ab  ")
    assert_text(s.trim(), "ab", "the view drops the surrounding blanks")
    assert_count(s.len_bytes(), 6, "the string keeps its bytes")
  }

  #[test]
  fn strip_prefix_answers_remainder() {
    s := String::<Global>::from("abc")
    rest := s.strip_prefix("ab").or_panic("the prefix is there")
    assert_text(rest, "c", "the remainder follows the prefix")
    assert(s.strip_prefix("zz").is_none(), "a missing prefix has no remainder")
  }

  #[test]
  fn split_at_answers_both_halves() {
    s := String::<Global>::from("abcd")
    match s.split_at(2) {
      Option::Some((left, right)) => {
        assert_text(left, "ab", "the left half ends at the position")
        assert_text(right, "cd", "the right half starts there")
      }
      Option::None => {
        panic("offset 2 is a boundary")
      }
    }
  }

  #[test]
  fn eq_ignore_ascii_case_ignores_case() {
    s := String::<Global>::from("AbC")
    assert(s.eq_ignore_ascii_case("aBc"), "case is the only difference")
    assert(!s.eq_ignore_ascii_case("abd"), "a differing letter is a difference")
  }

  // A string built and dropped in a loop leaves the allocator balanced.

  #[test]
  fn dropping_loop_built_strings_balances() {
    mut i := 0 as usize
    while i < 200 {
      mut s := String::<Global>::new()
      s.push_str("first ")
      s.push_str("second")
      assert_text(s.as_str(), "first second", "the buffer survived two growths")
      i = i + 1
    }
  }

  fn assert(ok: bool, what: str) {
    if !ok {
      panic(what)
    }
  }

  fn assert_count(actual: usize, expected: usize, what: str) {
    if actual != expected {
      panic(what)
    }
  }

  fn assert_text(actual: str, expected: str, what: str) {
    if actual != expected {
      panic(what)
    }
  }

  fn assert_byte(actual: u8, expected: u8, what: str) {
    if actual != expected {
      panic(what)
    }
  }
}

// Normalizes `s` to the requested form. The tables and the verdicts live
// in `alcy/std/unicode`; production of normalized text (which allocates)
// lives here, next to the owned string it returns.
fn normalize_string(s: str, decomposed: bool, compat: bool) -> String {
  mut codes: Vec<u32> := Vec::<u32>::new()
  mut rest := s
  loop {
    match rune_from_str(rest) {
      Option::None => {
        break
      }
      Option::Some(pair) => {
        r := pair.0
        w := pair.1
        rest = str_slice(rest, w, str_len(rest))
        decompose_into(r, compat, &mut codes)
      }
    }
  }
  order_codes(&mut codes)
  final_codes := if decomposed {
    codes
  } else {
    compose_codes(codes.as_slice())
  }
  mut out := String::<Global>::new()
  mut i := 0usize
  while i < final_codes.len() {
    push_encoded(&mut out, final_codes[i])
    i = i + 1usize
  }
  ret out
}

fn decompose_into(r: rune, compat: bool, out: &mut Vec<u32>) {
  decompose_code(r as u32, compat, out)
}

fn decompose_code(code: u32, compat: bool, out: &mut Vec<u32>) {
  if code >= 0xAC00u32 && code < 0xAC00u32 + 11172u32 {
    idx := code - 0xAC00u32
    push_code(out, 0x1100u32 + idx / 588u32)
    push_code(out, 0x1161u32 + (idx % 588u32) / 28u32)
    t := idx % 28u32
    if t != 0u32 {
      push_code(out, 0x11A7u32 + t)
    }
    ret
  }
  match canon_lookup(code) {
    Option::Some(pair) => {
      decompose_code(pair.0, compat, out)
      if pair.1 != 0xFFFFFFFFu32 {
        decompose_code(pair.1, compat, out)
      }
      ret
    }
    Option::None => {}
  }
  if compat {
    match compat_lookup(code) {
      Option::Some(i) => {
        off := std::unicode::tables::COMPAT_OFF[i]
        len := std::unicode::tables::COMPAT_LEN[i]
        mut k := 0u32
        while k < len {
          decompose_code(std::unicode::tables::COMPAT_POOL[(off + k) as usize], compat, out)
          k = k + 1u32
        }
        ret
      }
      Option::None => {}
    }
  }
  push_code(out, code)
}

fn push_code(out: &mut Vec<u32>, code: u32) {
  match rune_from_u32(code) {
    Option::Some(_) => {
      out.push(code)
    }
    Option::None => {}
  }
}

fn canon_lookup(code: u32) -> Option<(u32, u32)> {
  mut lo := 0usize
  mut hi := std::unicode::tables::CANON_CP_LEN
  while lo < hi {
    mid := (lo + hi) / 2usize
    if code < std::unicode::tables::CANON_CP[mid] {
      hi = mid
    } else if code > std::unicode::tables::CANON_CP[mid] {
      lo = mid + 1usize
    } else {
      ret Option::Some((std::unicode::tables::CANON_A[mid], std::unicode::tables::CANON_B[mid]))
    }
  }
  ret Option::None
}

fn compat_lookup(code: u32) -> Option<usize> {
  mut lo := 0usize
  mut hi := std::unicode::tables::COMPAT_CP_LEN
  while lo < hi {
    mid := (lo + hi) / 2usize
    if code < std::unicode::tables::COMPAT_CP[mid] {
      hi = mid
    } else if code > std::unicode::tables::COMPAT_CP[mid] {
      lo = mid + 1usize
    } else {
      ret Option::Some(mid)
    }
  }
  ret Option::None
}

fn combining_class_of(code: u32) -> u32 {
  mut lo := 0usize
  mut hi := std::unicode::tables::CCC_CP_LEN
  while lo < hi {
    mid := (lo + hi) / 2usize
    if code < std::unicode::tables::CCC_CP[mid] {
      hi = mid
    } else if code > std::unicode::tables::CCC_CP[mid] {
      lo = mid + 1usize
    } else {
      ret std::unicode::tables::CCC_VALUE[mid]
    }
  }
  ret 0u32
}

fn order_codes(codes: &mut Vec<u32>) {
  n := codes.len()
  mut run := 0usize
  while run < n {
    if combining_class_of(codes[run]) == 0u32 {
      run = run + 1usize
      continue
    }
    mut end := run
    while end < n && combining_class_of(codes[end]) != 0u32 {
      end = end + 1usize
    }
    mut i := run + 1usize
    while i < end {
      mut j := i
      while j > run && combining_class_of(codes[j - 1usize]) > combining_class_of(codes[j]) {
        tmp := codes[j - 1usize]
        codes[j - 1usize] = codes[j]
        codes[j] = tmp
        j = j - 1usize
      }
      i = i + 1usize
    }
    run = end
  }
}

fn compose_of(starter: u32, cp: u32) -> Option<u32> {
  if starter >= 0x1100u32 && starter < 0x1100u32 + 19u32 && cp >= 0x1161u32 && cp < 0x1161u32 + 21u32 {
    ret Option::Some(0xAC00u32 + ((starter - 0x1100u32) * 21u32 + (cp - 0x1161u32)) * 28u32)
  }
  if starter >= 0xAC00u32 && starter < 0xAC00u32 + 11172u32 {
    sidx := starter - 0xAC00u32
    if sidx % 28u32 == 0u32 && cp > 0x11A7u32 && cp < 0x11A7u32 + 28u32 {
      ret Option::Some(starter + (cp - 0x11A7u32))
    }
  }
  key := (starter as u64) << 42u64 | (cp as u64) << 21u64
  mut lo := 0usize
  mut hi := std::unicode::tables::COMPOSE_KEY_LEN
  while lo < hi {
    mid := (lo + hi) / 2usize
    entry := std::unicode::tables::COMPOSE_KEY[mid]
    if entry == key {
      ret Option::Some(std::unicode::tables::COMPOSE_OUT[mid])
    } else if entry < key {
      lo = mid + 1usize
    } else {
      hi = mid
    }
  }
  ret Option::None
}

fn compose_codes(codes: &[u32]) -> Vec<u32> {
  mut composed: Vec<u32> := Vec::<u32>::new()
  mut have_starter := false
  mut starter_at := 0usize
  mut max_ccc := 0u32
  mut i := 0usize
  while i < codes.len() {
    cp := codes[i]
    ccc := combining_class_of(cp)
    // Composable with the starter unless an intervening mark blocks it:
    // a class-0 scalar (spacing mark, Hangul jamo) needs a clean run,
    // a class-N mark needs no preceding mark of class >= N.
    mut can_compose := false
    if ccc == 0u32 {
      can_compose = max_ccc == 0u32
    } else {
      can_compose = ccc > max_ccc
    }
    if have_starter && can_compose {
      match compose_of(composed[starter_at], cp) {
        Option::Some(out_cp) => {
          composed[starter_at] = out_cp
          i = i + 1usize
          continue
        }
        Option::None => {}
      }
    }
    if ccc == 0u32 {
      starter_at = composed.len()
      have_starter = true
      max_ccc = 0u32
    } else if have_starter && ccc > max_ccc {
      max_ccc = ccc
    }
    composed.push(cp)
    i = i + 1usize
  }
  ret composed
}

fn push_encoded(out: &mut String, cp: u32) {
  if cp < 0x80u32 {
    out.push_byte_unchecked(cp as u8)
  } else if cp < 0x800u32 {
    out.push_byte_unchecked((0xC0u32 | (cp >> 6u32)) as u8)
    out.push_byte_unchecked((0x80u32 | (cp & 0x3Fu32)) as u8)
  } else if cp < 0x10000u32 {
    out.push_byte_unchecked((0xE0u32 | (cp >> 12u32)) as u8)
    out.push_byte_unchecked((0x80u32 | ((cp >> 6u32) & 0x3Fu32)) as u8)
    out.push_byte_unchecked((0x80u32 | (cp & 0x3Fu32)) as u8)
  } else {
    out.push_byte_unchecked((0xF0u32 | (cp >> 18u32)) as u8)
    out.push_byte_unchecked((0x80u32 | ((cp >> 12u32) & 0x3Fu32)) as u8)
    out.push_byte_unchecked((0x80u32 | ((cp >> 6u32) & 0x3Fu32)) as u8)
    out.push_byte_unchecked((0x80u32 | (cp & 0x3Fu32)) as u8)
  }
}

#[when(testing)] {
  #[test]
  fn nfc_composes_decomposed_text() {
    s := String::<Global>::from("e\u{0301}")
    assert(s.nfc().as_str() == "\u{00e9}", "e-acute composes")
    assert(s.nfc().as_str() == String::<Global>::from("\u{00e9}").as_str(), "matches precomposed")
  }

  #[test]
  fn nfd_decomposes_precomposed_text() {
    s := String::<Global>::from("\u{00e9}")
    assert(s.nfd().as_str() == "e\u{0301}", "e-acute decomposes")
  }

  #[test]
  fn nfc_keeps_compatibility_text_alone() {
    s := String::<Global>::from("\u{FB03}")
    assert(s.nfc().as_str() == "\u{FB03}", "ligature stays in nfc")
    assert(s.nfkc().as_str() == "ffi", "ligature folds in nfkc")
  }

  #[test]
  fn nfkd_folds_compatibility_text() {
    s := String::<Global>::from("\u{FF21}")
    assert(s.nfkc().as_str() == "A", "fullwidth A folds")
    assert(s.nfkd().as_str() == "A", "fullwidth A decomposes")
  }

  #[test]
  fn ascii_is_unchanged_by_every_form() {
    s := String::<Global>::from("hello")
    assert(s.nfc().as_str() == "hello", "nfc ascii")
    assert(s.nfd().as_str() == "hello", "nfd ascii")
    assert(s.nfkc().as_str() == "hello", "nfkc ascii")
    assert(s.nfkd().as_str() == "hello", "nfkd ascii")
  }
}
