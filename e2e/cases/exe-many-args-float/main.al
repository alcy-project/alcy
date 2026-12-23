// A call with seven integer arguments spills into the outgoing area while
// the caller keeps float scratch registers live. Neither the outgoing
// writes nor the callee may disturb the caller's borrowed registers.
#[allow("too-many-arguments", reason = "this case exercises an 8-argument call ABI")]
fn take(a: i64, b: i64, c: i64, d: i64, e: i64, f: i64, g: i64, h: f64) -> i64 {
  ret a + b + c + d + e + f + g + (h as i64)
}

fn main() -> i32 {
  mut x := 1.5f64
  mut i := 0i64
  while i < 4 {
    x = x * 2.0f64
    i = i + 1
  }
  sum := take(1, 2, 3, 4, 5, 6, 7, x)
  if sum != 52i64 {
    ret 1
  }
  println("{}", sum)
  ret 0
}
