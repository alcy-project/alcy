// A name the prelude offers resolves through the package root: the
// explicit use is the same import the injected one is, and it shadows
// it rather than colliding with it.
use core::Eq

fn first_eq<T: Eq>(a: T, b: T) -> bool {
  ret a == b
}

fn main() -> i32 {
  if !first_eq(2, 2) {
    ret 1
  }
  ret 0
}
