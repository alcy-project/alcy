// A generic function needs its type arguments as a value; the bare
// name is not one.
fn pick<T>(x: T) -> T {
  ret x
}

fn main() -> i32 {
  f := pick
  ret f(1i32)
}
