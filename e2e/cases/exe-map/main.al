// `HashMap<String, V>` keeps its keys by value: a key built outside survives the
// source buffer being overwritten, growth rehashes every live entry,
// and removal leaves a tombstone that a later insert reuses.
fn key(i: i32) -> String {
  mut s := String::with_capacity(2 as usize)
  s.push_char(char_from_u8((48 + i / 10) as u8).or_panic("an ASCII digit"))
  s.push_char(char_from_u8((48 + i % 10) as u8).or_panic("an ASCII digit"))
  ret s
}

fn get_str(m: &HashMap < String, i32 >, key: str) -> Option<&i32> {
  ret m.get(&String::from(key))
}

fn get_mut_str(m: &mut HashMap < String, i32 >, key: str) -> Option<&mut i32> {
  ret m.get_mut(&String::from(key))
}

fn contains_str(m: &HashMap < String, i32 >, key: str) -> bool {
  ret m.contains(&String::from(key))
}

fn remove_str(m: &mut HashMap < String, i32 >, key: str) -> Option<i32> {
  ret m.remove(&String::from(key))
}

fn main() -> i32 {
  mut m := HashMap::<String, i32>::new()
  if !m.is_empty() {
    ret 1
  }
  if get_str(&m, "a").is_some() {
    ret 2
  }
  _ := m.insert(String::from("a"), 1i32)
  _ := m.insert(String::from("b"), 2i32)
  if m.len() != 2 {
    ret 3
  }
  if *get_str(&m, "a").or_panic("expected a value") != 1 {
    ret 4
  }
  mut q := get_mut_str(&mut m, "b").or_panic("expected a value")
  *q = 20i32
  if *get_str(&m, "b").or_panic("expected a value") != 20 {
    ret 5
  }
  // Overwriting an existing key reports the old value and keeps the
  // length.
  if m.insert(String::from("a"), 3i32).or_panic("expected a value") != 1 {
    ret 6
  }
  if m.len() != 2 {
    ret 7
  }
  if !contains_str(&m, "a") {
    ret 8
  }
  if remove_str(&mut m, "a").or_panic("expected a value") != 3 {
    ret 9
  }
  if m.len() != 1 {
    ret 10
  }
  if remove_str(&mut m, "zz").is_some() {
    ret 11
  }

  // The map owns the key it stores, independent of any source buffer.
  mut src := String::with_capacity(4 as usize)
  src.push_str("name")
  _ := m.insert(String::from("name"), 7i32)
  src.clear()
  src.push_str("xxxx")
  if !contains_str(&m, "name") {
    ret 12
  }

  // Enough distinct keys to force several growths.
  mut i := 0
  while i < 50 {
    k := key(i)
    _ := m.insert(k, i + 100)
    i = i + 1
  }
  i = 0
  while i < 50 {
    k := key(i)
    if *m.get(&k).or_panic("expected a value") != i + 100 {
      ret 13
    }
    i = i + 1
  }
  if m.len() != 52 {
    ret 14
  }

  // Removing every third key opens holes; reinserting refills them.
  i = 0
  while i < 50 {
    if i % 3 == 0 {
      k := key(i)
      if remove_str(&mut m, k.as_str()).is_none() {
        ret 15
      }
    }
    i = i + 1
  }
  if m.len() != 52 as usize - 17 {
    ret 16
  }
  i = 0
  while i < 50 {
    if i % 3 == 0 {
      k := key(i)
      _ := m.insert(k, i + 200)
    }
    i = i + 1
  }
  i = 0
  while i < 50 {
    k := key(i)
    mut want := i + 100
    if i % 3 == 0 {
      want = i + 200
    }
    if *m.get(&k).or_panic("expected a value") != want {
      ret 17
    }
    i = i + 1
  }

  m.clear()
  if !m.is_empty() {
    ret 18
  }
  if contains_str(&m, "name") {
    ret 19
  }
  ret 0
}
