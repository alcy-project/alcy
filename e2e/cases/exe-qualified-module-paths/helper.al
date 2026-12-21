pub enum Color {
  Red,
  Green,
}

pub enum Box {
  Some(i32),
  None,
}

pub struct Wrap {
  pub n: i32,
}

impl Wrap {
  pub const TWICE: i32 := 2

  pub fn new(n: i32) -> Wrap {
    ret Wrap { n: n }
  }
}

pub const LIMIT: i32 := 42

pub fn grab(n: i32) -> i32 {
  ret n
}
