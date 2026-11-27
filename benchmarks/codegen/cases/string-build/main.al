fn main() -> i32 {
  mut s := String::new()
  mut i := 0usize
  while i < 2000 {
    s.push_str("value=")
    i = i + 1
  }
  println("{}", s.len_bytes())
  ret 0
}
