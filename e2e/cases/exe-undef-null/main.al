fn poke(p: *mut i32) {
  unsafe {
    mut r := &mut *p
    *r = 7
  }
}

fn main() -> i32 {
  unsafe { poke(0 as *mut i32) }
  ret 0
}
