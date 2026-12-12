fn main() -> i32 {
  mut v := Vec::<u8>::with_capacity(4usize)
  v.push(7u8)
  v[1] = 9u8
  ret 0
}
