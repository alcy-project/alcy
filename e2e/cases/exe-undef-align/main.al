fn poke(p: *mut u64) {
  unsafe {
    mut r := &mut *p
    *r = 1
  }
}

fn main() -> i32 {
  mut one := 1u8
  // One byte up from whatever address `one` took: a u64 view of it is
  // misaligned on every target.
  base := (&mut one as *mut u8 as usize | 1) as *mut u64
  unsafe { poke(base) }
  ret 0
}
