// The declaration states the precondition, and the checker refuses a
// declaration that leaves it out.
intrinsic fn memcopy_bytes(dst: *mut u8, src: *u8, n_bytes: usize)

fn main() {}
