// A builtin type belongs to the staged project, so a program cannot add
// methods to one.
impl str {
  fn shout(self: &Self) -> i32 {
    ret 1
  }
}

fn main() -> i32 {
  ret 0
}
