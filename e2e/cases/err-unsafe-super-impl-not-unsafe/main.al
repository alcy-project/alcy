unsafe spec Base {
  fn probe(self: &Self) -> i32
}

spec Sub: Base {
}

struct Anvil {
  hit: i32,
}

impl Sub for Anvil {
}

fn main() -> i32 {
  ret 0
}
