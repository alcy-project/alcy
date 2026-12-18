// Calling through a C function pointer is an operation the opt-in
// covers, like calling a declaration.
extern "C" fn bump(x: i32) -> i32 {
  ret x + 1i32
}

fn main() -> i32 {
  f := bump
  ret f(41i32)
}
