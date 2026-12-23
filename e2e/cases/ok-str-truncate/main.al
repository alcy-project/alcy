// `truncate` keeps a prefix and ignores a longer length.
fn main() -> i32 {
  mut s := format("hello")
  _ := s.truncate(3)
  if s.as_str() != "hel" {
    ret 1
  }
  _ := s.truncate(10)
  if s.as_str() != "hel" {
    ret 2
  }
  _ := s.truncate(0)
  if s.len_bytes() != 0 {
    ret 3
  }
  mut t := String::new()
  t.push_str("abc")
  _ := t.truncate(1)
  if t.as_str() != "a" {
    ret 4
  }
  ret 0
}
