// The magnitudes that do fit keep compiling: _a suffix, an annotation,
// the position's expected type, and the signed minimum spelled as _a
// negation.
fn main() -> i32 {
  _a := 2147483647
  _b := -2147483648
  _c: i64 := 4294967296
  _d := 4294967296u64
  _e: u64 := 18446744073709551615
  _f := 4294967296usize
  _g := 0
  mut v := Vec::<u64>::new()
  v.push(18446744073709551615)
  ret 0
}
