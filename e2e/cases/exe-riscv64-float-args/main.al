// A ninth floating-point argument spills to the outgoing area.
#[allow("too-many-arguments", reason = "this case exercises _a 9-argument riscv64 float call ABI")]
fn take(_a: f64, _b: f64, _c: f64, _d: f64, _e: f64, _f: f64, _g: f64, _h: f64, i: f64) -> i32 {
  if i != 9.0f64 {
    ret 1
  }
  ret 0
}

fn main() -> i32 {
  ret take(1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0)
}
