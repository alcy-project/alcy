struct P {
  pub used: i32,
  spare: i32,
  pub extra: i32,
}

fn main() -> i32 {
  p := P { used: 1, spare: 2, extra: 3 }
  ret p.used + p.spare + p.extra
}
