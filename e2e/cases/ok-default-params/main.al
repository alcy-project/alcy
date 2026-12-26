// A defaulted trailing parameter instantiates from its default when a
// use spells no argument for it, and from the spelled one when it does.

struct Slot<T = i32> {
  value: T,
}

enum Maybe<T = u8> {
  Some(T),
  None,
}

impl<T> Slot<T> {
  fn get(self: &Slot<T>) -> T {
    ret self.value
  }
}

impl<T> Maybe<T> {
  fn is_some(self: &Maybe<T>) -> bool {
    ret match self {
      Maybe::Some(_) => true,
      Maybe::None => false,
    }
  }
}

fn main() -> i32 {
  // The default fills: `Slot` alone is `Slot<i32>`.
  a: Slot := Slot { value: 7 }
  b := a.get()

  // A spelled argument overrides it.
  c: Slot<u8> := Slot { value: 9u8 }
  d: u32 := c.get() as u32

  // An enum's default behaves the same, through the bare spelling.
  m: Maybe := Maybe::None

  mut total := b + d as i32
  if m.is_some() {
    total += 1
  }
  ret total
}
