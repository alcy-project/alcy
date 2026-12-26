spec Rotor {
  unsafe fn spin(self: &Self) -> i32
}

struct Top {
  spins: i32,
}

unsafe impl Rotor for Top {
  fn spin(self: &Top) -> i32 {
    ret self.spins
  }
}

fn main() -> i32 {
  ret 0
}
