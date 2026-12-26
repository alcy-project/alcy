unsafe spec Door {
  unsafe fn open(self: &Self) -> i32
}

struct Chest {
  prize: i32,
}

unsafe impl Door for Chest {
  unsafe fn open(self: &Chest) -> i32 {
    ret self.prize
  }
}

fn main() -> i32 {
  c := Chest { prize: 5 }
  ret unsafe { c.open() }
}
