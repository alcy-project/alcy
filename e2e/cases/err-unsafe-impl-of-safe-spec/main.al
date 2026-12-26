spec Tiny {
  fn tag(self: &Self) -> i32
}

struct Pea {
  n: i32,
}

unsafe impl Tiny for Pea {
  fn tag(self: &Pea) -> i32 {
    ret self.n
  }
}

fn main() -> i32 {
  ret 0
}
