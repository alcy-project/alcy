enum Choice {
  A,
  B,
}

fn pick(c: &Choice) -> i32 {
  ret match c {
    Choice::A => 1,
    Choice::B => 2,
  }
}

fn main() -> i32 {
  mut buf := Choice::A
  unsafe {
    mut p := &mut buf as *mut Choice as *mut u8
    mut r := &mut *p
    *r = 9
  }
  ret pick(&buf)
}
