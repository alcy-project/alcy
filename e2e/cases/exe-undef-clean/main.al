fn poke(p: *mut i32) {
  unsafe {
    mut r := &mut *p
    *r = 7
  }
}

fn main() -> i32 {
  mut v := 0i32
  unsafe { poke(&mut v as *mut i32) }
  println("{}", v)
  ret 0
}
