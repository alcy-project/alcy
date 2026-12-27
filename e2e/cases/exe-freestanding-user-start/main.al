// A program that owns the kernel's entry itself: `#[mangle(never)] fn
// _start` is the ELF entry, the compiler synthesizes no wrapper of
// that name, and the program needs no `main`. The exit syscall is the
// program's to spell; the exit number is the kernel's, per arch.
use std::arch::syscall::syscall1

#[when(target.os == "linux" && target.arch == "x86_64")]
const SYS_EXIT: i64 := 60

#[when(target.os == "linux" && target.arch == "riscv64")]
const SYS_EXIT: i64 := 93

#[when(target.os == "linux" && target.arch == "aarch64")]
const SYS_EXIT: i64 := 93

#[mangle(never)]
unsafe fn _start() -> i32 {
  _ := unsafe { syscall1(SYS_EXIT, 7) }
  ret 0
}
