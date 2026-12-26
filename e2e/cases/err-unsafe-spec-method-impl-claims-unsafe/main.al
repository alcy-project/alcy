spec Lamp {
  fn glow(self: &Self) -> i32
}

struct Bulb {
  watts: i32,
}

impl Lamp for Bulb {
  unsafe fn glow(self: &Bulb) -> i32 {
    ret self.watts
  }
}

fn main() -> i32 {
  ret 0
}
