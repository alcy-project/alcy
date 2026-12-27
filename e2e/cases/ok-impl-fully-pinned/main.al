struct V<T, A> {
  v: T,
  a: A,
}

// Every target argument is pinned: the block registers under the
// instantiation it spells, beside the generic blocks over the same
// type.
impl V<i32, u8> {
  fn tag(self: &V<i32, u8>) -> u8 {
    ret self.a
  }
}

impl<T, A> V<T, A> {
  fn value(self: &V<T, A>) -> T {
    ret self.v
  }
}

fn main() -> i32 {
  v: V<i32, u8> := V { v: 8, a: 1u8 }
  ret v.value() + v.tag() as i32
}
