// A function type written in an annotation position resolves its
// parameters one by one, and each resolution can instantiate a generic
// nominal: `Leaf<i32>` and `Pair<i32, i32>` are created while the first
// parameter resolves, `Leaf<u8>` and `Pair<u8, u8>` while the second
// does. The parameter-type copies form one contiguous range, so they
// must be appended only after every parameter has resolved.
struct Leaf<T> {
  slot: T,
}

struct Pair<S, T> {
  first: S,
  second: T,
}

struct Holder {
  run: extern "C" fn (*Pair<Leaf<i32>, Leaf<i32>>, *Pair<Leaf<u8>, Leaf<u8>>) -> i32,
}

extern "C" fn zero(_a: *Pair<Leaf<i32>, Leaf<i32>>, _b: *Pair<Leaf<u8>, Leaf<u8>>) -> i32 {
  ret 0i32
}

fn main() -> i32 {
  _h := Holder { run: zero }
  ret 0
}
