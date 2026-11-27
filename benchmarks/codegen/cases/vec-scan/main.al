fn main() -> i32 {
  mut v := Vec::<u64>::from_fn(10000, (i: usize) -> (i as u64) * 7u64)
  mut sum := 0u64
  mut i := 0usize
  while i < v.len() {
    sum = sum + v[i]
    i = i + 1
  }
  println("{}", sum % 1000000007u64)
  ret 0
}
