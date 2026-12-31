fn poke(p: *mut u64) {
  unsafe {
    mut r := &mut *p
    *r = 1
  }
}

fn main() -> i32 {
  mut one := 1u8
  base := &mut one as *mut u8 as *mut u64
  unsafe { poke(base) }
  ret 0
}
