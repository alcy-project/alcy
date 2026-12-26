spec Fuse {
  unsafe fn blow(self: &Self) -> i32
}

struct Wire {
  amps: i32,
}

unsafe impl Fuse for Wire {
  unsafe fn blow(self: &Wire) -> i32 {
    ret self.amps
  }
}

fn main() -> i32 {
  w := Wire { amps: 3 }
  ret w.blow()
}
