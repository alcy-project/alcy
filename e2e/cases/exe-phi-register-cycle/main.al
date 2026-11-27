// A loop whose carried values form a cycle between block parameters.
// The register allocator must keep both values distinct across turns.
fn main() -> i32 {
  mut a := 0i64
  mut b := 1i64
  mut i := 0i64
  while i < 32 {
    next := a + b
    a = b
    b = next
    i = i + 1
  }
  if b != 3524578i64 {
    ret 1
  }
  println("{}", b)
  ret 0
}
