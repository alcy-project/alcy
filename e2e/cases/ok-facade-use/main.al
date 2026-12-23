// A name the prelude offers resolves through the package root: the
// explicit use is the same import the injected one is, and it shadows
// it rather than colliding with it. The same reach works for a
// qualified path: a type, a variant, and a call all name the facade's
// surface without a use.
#[allow("redundant-import", reason = "the explicit prelude import is what this case exercises")]
use core::Eq

fn first_eq<T: Eq>(a: T, b: T) -> bool {
  ret a == b
}

fn main() -> i32 {
  if !first_eq(2, 2) {
    ret 1
  }
  if !core::all([2i32, 3i32].iter(), [](x: &i32) -> *x > 1i32) {
    ret 2
  }
  wrapped: core::Option<i32> := core::Option::None
  match wrapped {
    core::Option::None => {}
    core::Option::Some(_) => {
      ret 3
    }
  }
  ret 0
}
