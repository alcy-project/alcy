// A library type with the same buffer-and-length shape as Vec still uses
// its own Index implementation, including its own panic message.
fn main() -> i32 {
  s := String::from("abc")
  b := s[9]
  println("{}", b)
  ret 0
}
