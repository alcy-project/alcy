// An intrinsic whose precondition the compiler cannot check is
// declared unsafe, and its call sites need the opt-in too.
unsafe intrinsic fn memcopy_bytes(dst: *mut u8, src: *u8, n_bytes: usize)

fn main() {
  mut a := 1u8
  b := 2u8
  memcopy_bytes(&mut a as *mut u8, &b as *u8, 1)
  _ := a
}
