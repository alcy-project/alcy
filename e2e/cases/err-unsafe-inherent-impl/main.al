struct Ledger {
  rows: i32,
}

unsafe impl Ledger {
  fn total(self: &Ledger) -> i32 {
    ret self.rows
  }
}

fn main() -> i32 {
  ret 0
}
