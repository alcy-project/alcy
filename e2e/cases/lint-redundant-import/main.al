use std::core::all

fn main() -> i32 {
  ret if all([2i32].iter(), [](x: &i32) -> *x > 1i32) {
    0
  } else {
    1
  }
}
