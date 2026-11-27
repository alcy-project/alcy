fn main() -> i32 {
  mut total := 0usize
  mut i := 0usize
  while i < 2000 {
    mut v := Vec::<u64>::from_fn(32, (j: usize) -> j as u64)
    total = total + v.len()
    i = i + 1
  }
  println("{}", total)
  ret 0
}
