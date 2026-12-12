fn main() -> i32 {
  mut a := 41u8
  b := 1u8
  unsafe { memcopy_bytes(&mut a as *mut u8, &b as *u8, 1) }
  ret a as i32 - b as i32
}
