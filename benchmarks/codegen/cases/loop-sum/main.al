fn main() -> i32 {
  mut sum := 0u64
  mut i := 0u64
  while i < 100000 {
    sum = sum + i * 31u64
    i = i + 1
  }
  println("{}", sum % 1000000007u64)
  ret 0
}
