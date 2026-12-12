fn main() -> i32 {
  mut v := Vec::<u8>::with_capacity(4usize)
  v.push(7u8)
  ret v[2] as i32
}
