unsafe spec Door {
  fn peek(self: &Self) -> i32

  unsafe fn open(self: &Self) -> i32
}

struct Chest {
  prize: i32,
}

unsafe impl Door for Chest {
  fn peek(self: &Chest) -> i32 {
    ret self.prize
  }

  unsafe fn open(self: &Chest) -> i32 {
    ret self.prize + 1
  }
}

fn main() -> i32 {
  c := Chest { prize: 5 }
  peeked := c.peek()
  ret unsafe { c.open() } + peeked
}
