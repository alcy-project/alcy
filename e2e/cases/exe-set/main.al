// `Set` is a thin wrapper over `HashMap<String, ()>`. Its methods reach the map
// through `self.map`, so the wrapper also pins that a method on a
// field borrows the field rather than a copy of it: a copy would
// insert into a temporary and leave the set empty.
fn key(i: i32) -> String {
  mut s := String::with_capacity(2 as usize)
  s.push_char(char_from_u8((48 + i / 10) as u8).or_panic("an ASCII digit"))
  s.push_char(char_from_u8((48 + i % 10) as u8).or_panic("an ASCII digit"))
  ret s
}

fn contains_str(s: &HashSet<String>, key: str) -> bool {
  ret s.contains(&String::from(key))
}

fn remove_str(s: &mut HashSet<String>, key: str) -> bool {
  ret s.remove(&String::from(key))
}

fn main() -> i32 {
  mut s := HashSet::<String>::new()
  if !s.is_empty() {
    ret 1
  }
  if !s.insert(String::from("x")) {
    ret 2
  }
  if s.insert(String::from("x")) {
    ret 3
  }
  if !contains_str(&s, "x") {
    ret 4
  }
  if s.len() != 1 {
    ret 5
  }
  if !remove_str(&mut s, "x") {
    ret 6
  }
  if remove_str(&mut s, "x") {
    ret 7
  }
  if !s.is_empty() {
    ret 8
  }

  // Keys built in a callee outlive the callee's string, and the set
  // grows past its first table.
  mut i := 0
  while i < 40 {
    k := key(i)
    if !s.insert(k) {
      ret 9
    }
    i = i + 1
  }
  if s.len() != 40 {
    ret 10
  }
  i = 0
  while i < 40 {
    if i % 2 == 0 {
      k := key(i)
      if !remove_str(&mut s, k.as_str()) {
        ret 11
      }
    }
    i = i + 1
  }
  if s.len() != 20 {
    ret 12
  }
  if contains_str(&s, "00") {
    ret 13
  }
  if !contains_str(&s, "01") {
    ret 14
  }

  s.clear()
  if !s.is_empty() {
    ret 15
  }
  if contains_str(&s, "01") {
    ret 16
  }
  ret 0
}
