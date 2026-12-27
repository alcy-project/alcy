// A program that owns the kernel's entry itself: `#[mangle(never)] fn
// _start` is the ELF entry, the compiler synthesizes no wrapper of
// that name, and the program needs no `main`. The exit syscall is the
// program's to spell.
use std::arch::syscall::syscall1

#[mangle(never)]
unsafe fn _start() -> i32 {
  _ := unsafe { syscall1(60, 7) }
  ret 0
}
