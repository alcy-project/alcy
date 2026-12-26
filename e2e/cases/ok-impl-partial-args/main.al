struct V<T, A> {
  v: T,
  a: A,
}

impl<T> V<T, u8> {
  fn tag(self: &V<T, u8>) -> u8 {
    ret 7u8
  }
}

fn main() -> i32 {
  v: V<i32, u8> := V { v: 1, a: 2u8 }
  ret v.tag() as i32 + v.v
}
