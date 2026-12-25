// The aarch64 inline asm whitelist end to end. The compile is the
// statement under test; nothing here executes the syscall.
unsafe fn raw_write(fd: i64, buf: *u8, len: i64) -> i64 {
  unsafe {
    ret asm (
      "svc",
      inout("x0") fd,
      in ("x1") buf as usize,
      in ("x2") len,
      in ("x8") 64,
    )
  }
}

fn main() -> i32 {
  msg := "hello from aarch64 asm\n"
  view := str_bytes(msg)
  n := unsafe { raw_write(1, unsafe { slice_at(view, 0) } as *u8, view.len() as i64) }
  if n != view.len() as i64 {
    ret 1
  }
  ret 0
}
