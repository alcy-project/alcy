// The direct backends' extern path: a call into the C library whose
// answer comes back through the dynamic loader, and a pointer to a
// string literal the C library reads. A freestanding build cannot say
// any of this, so the qemu sweeps link this one against the cross C
// library.
extern "C" {
  fn getpid() -> i32

  fn write(fd: i32, buf: *u8, len: usize) -> isize
}

fn main() -> i32 {
  msg := "hello from alcy\n"
  view := str_bytes(msg)
  n := unsafe { write(1, unsafe { slice_at(view, 0) } as *u8, view.len()) }
  if n != view.len() as isize {
    ret 1
  }
  if unsafe { getpid() } <= 0 {
    ret 2
  }
  ret 0
}
