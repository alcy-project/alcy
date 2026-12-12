// A byte insert past the length answers an error, and the string
// keeps the bytes it held.
fn main() -> i32 {
  mut s := format("ab")
  match s.insert_str(5, "X") {
    Result::Ok(_) => {
      ret 1
    }
    Result::Err(_) => {}
  }
  if s.as_str() != "ab" {
    ret 2
  }
  ret 0
}
