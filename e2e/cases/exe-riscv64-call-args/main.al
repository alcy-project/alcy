// A ninth argument no longer fits _a register. The caller spills it into
// the frame's outgoing area and the callee reads it back from there.
#[allow("too-many-arguments", reason = "this case exercises _a 9-argument riscv64 call ABI")]
fn take(_a: i64, _b: i64, _c: i64, _d: i64, _e: i64, _f: i64, _g: i64, _h: i64, i: i64) -> i32 {
  ret i as i32
}

fn main() -> i32 {
  ret take(1, 2, 3, 4, 5, 6, 7, 8, 9)
}
