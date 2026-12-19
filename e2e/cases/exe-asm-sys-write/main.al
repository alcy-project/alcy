// Inline asm end to end: a raw write(2) through a syscall. The
// template is straight-line and the output comes back in rax.
unsafe fn raw_write(fd: i64, buf: *u8, len: i64) -> i64 {
  unsafe {
    ret asm (
      "syscall",
      inout("rax") 1,
      in ("rdi") fd,
      in ("rsi") buf as usize,
      in ("rdx") len,
      clobber("rcx", "r11", "memory"),
    )
  }
}

fn main() -> i32 {
  msg := "hello from asm\n"
  view := str_bytes(msg)
  n := unsafe { raw_write(1, unsafe { slice_at(view, 0) } as *u8, view.len() as i64) }
  if n != view.len() as i64 {
    ret 1
  }
  ret 0
}
