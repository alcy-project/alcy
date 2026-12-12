// Zero-sized values move through the storage primitives and the
// containers built on them: a raw block, `Vec`, `Box`, `Option`, a
// struct field, and a hash table whose values are units.
struct WithUnit {
  tag: u8,
  unit: (),
}

fn unit_get(m: &HashMap < String, () >) -> Option<&()> {
  ret m.get(&String::from("a"))
}

fn unit_removed(m: &mut HashMap < String, () >) -> bool {
  ret m.remove(&String::from("a")).is_some()
}

fn main() -> i32 {
  if size_of::<()>() != 0 as usize {
    ret 1
  }
  if size_of::<WithUnit>() != 1 as usize {
    ret 2
  }

  // A raw block of zero-sized elements.
  mut block := unsafe { alloc::<()>(4) }
  mut i := 0 as usize
  while i < 4 {
    uninit_write(unsafe { elem_ptr(block, i) }, ())
    i = i + 1
  }
  _ := *unsafe { uninit_assume(elem_ptr(block, 2)) }
  unsafe { dealloc(block, 4) }

  // A vector of units crosses a growth.
  mut v := Vec::<()>::new()
  mut k := 0
  while k < 40 {
    v.push(())
    k = k + 1
  }
  if v.len() != 40 as usize {
    ret 3
  }

  // A box and an option carry units.
  mut b := Box::<()>::new(())
  _ := *b.get()
  mut o := Option::<()>::Some(())
  match o {
    Option::Some(_) => {}
    Option::None => {
      ret 4
    }
  }

  // A struct field of unit type stores beside its neighbours.
  mut s := WithUnit { tag: 3, unit: () }
  s.unit = ()
  if s.tag != 3 {
    ret 5
  }

  // A table whose values are units crosses a growth too.
  mut m := HashMap::<String, ()>::new()
  _ := m.insert(String::from("a"), ())
  mut n := 0
  while n < 40 {
    _ := m.insert(String::from("filler"), ())
    n = n + 1
  }
  if m.len() != 2 as usize {
    ret 6
  }
  if unit_get(&m).is_none() {
    ret 7
  }
  mut seen := 0 as usize
  for (_, unit) in m.iter() {
    _ := *unit
    seen = seen + 1
  }
  if seen != 2 as usize {
    ret 8
  }
  if !unit_removed(&mut m) {
    ret 9
  }

  ret 0
}
