// A loop-carried value is read after a call on every turn. The register
// allocator must keep it in a callee-saved register across the call.
fn bump(x: i64) -> i64 {
  ret x + 1
}

fn main() -> i32 {
  mut i := 0i64
  mut sum := 0i64
  while i < 10 {
    sum = sum + bump(i)
    i = i + 1
  }
  if sum != 55i64 {
    ret 1
  }
  println("{}", sum)
  ret 0
}
