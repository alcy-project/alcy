// A constant whose initializer is a float literal keeps the digits'
// value at its own type: the const evaluator parses once, at the type
// the checker fixed, and a use reads that value whole.
const WIDE: f64 := 1.7976931348623157e308f64
const HALF: f32 := 0.5f32

fn main() -> i32 {
  if WIDE < 1.0e308f64 {
    ret 1
  }
  if HALF < 0.4f32 || HALF > 0.6f32 {
    ret 2
  }
  if WIDE - 1.0e308f64 < 7.0e307f64 {
    ret 3
  }
  ret 0
}
