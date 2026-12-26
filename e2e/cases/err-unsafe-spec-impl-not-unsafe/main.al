unsafe spec Vault {
  fn pick(self: &Self) -> i32
}

struct Lock {
  pins: i32,
}

impl Vault for Lock {
  fn pick(self: &Lock) -> i32 {
    ret self.pins
  }
}

fn main() -> i32 {
  ret 0
}
