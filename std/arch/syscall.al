// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Raw Linux system calls for the architectures with a code
// generator today: the numbers are the kernel's own, the register
// assignment and the clobbers are the target's. Everything here is the
// thinnest possible exposure of the kernel's calling convention; the
// libc-less path uses it, and a hosted build may too. The error
// convention is the kernel's: a negative value is the negated errno.

#[when(target.os == "linux")] {
  // `open(2)` flag octets and the directory the descriptor names, the
  // same on every Linux architecture.
  pub const AT_FDCWD: i64 := -100

  pub const O_RDONLY: i64 := 0

  pub const O_WRONLY: i64 := 1

  pub const O_CREAT: i64 := 64

  pub const O_TRUNC: i64 := 512

  // The `*at` calls' flags: `unlinkat(2)` removing a directory, and
  // the `statx(2)` mask bit set for type, mode, links, size, times.
  pub const AT_REMOVEDIR: i64 := 512

  pub const STATX_BASIC_STATS: i64 := 2047

  // The mode `open(2)` receives for a created file: 0666.
  pub const MODE_CREATE: i64 := 438

  // `mmap(2)` protections and sharing, the same on every Linux
  // architecture. `MS_SYNC` answers a mapped write the file owns now,
  // not eventually.
  pub const PROT_READ: i64 := 1

  pub const PROT_WRITE: i64 := 2

  pub const MAP_SHARED: i64 := 1

  pub const MAP_PRIVATE: i64 := 2

  pub const MS_SYNC: i64 := 4

  pub const SEEK_SET: i64 := 0

  pub const SEEK_END: i64 := 2
}

#[when(target.os == "linux" && target.arch == "x86_64")] {
  pub const SYS_READ: i64 := 0

  pub const SYS_WRITE: i64 := 1

  pub const SYS_CLOSE: i64 := 3

  pub const SYS_FDATASYNC: i64 := 75

  pub const SYS_FSYNC: i64 := 74

  pub const SYS_LSEEK: i64 := 8

  pub const SYS_MMAP: i64 := 9

  pub const SYS_MUNMAP: i64 := 11

  pub const SYS_MSYNC: i64 := 26

  pub const SYS_GETPID: i64 := 39

  pub const SYS_OPENAT: i64 := 257

  pub const SYS_MKDIRAT: i64 := 258

  pub const SYS_UNLINKAT: i64 := 263

  pub const SYS_RENAMEAT: i64 := 264

  pub const SYS_RENAMEAT2: i64 := 316

  pub const SYS_FTRUNCATE: i64 := 77

  pub const SYS_STATX: i64 := 332

  // `nr` goes in rax and comes back with the result, so the input and
  // the output share the register. rcx and r11 are the two the kernel
  // clobbers.
  pub unsafe fn syscall0(nr: i64) -> i64 {
    ret unsafe { asm("syscall", inout("rax") nr, clobber("rcx", "r11", "memory")) }
  }

  pub unsafe fn syscall1(nr: i64, a: i64) -> i64 {
    ret unsafe { asm("syscall", inout("rax") nr, in("rdi") a, clobber("rcx", "r11", "memory")) }
  }

  pub unsafe fn syscall2(nr: i64, a: i64, b: i64) -> i64 {
    ret unsafe {
      asm("syscall", inout("rax") nr, in("rdi") a, in("rsi") b, clobber("rcx", "r11", "memory"))
    }
  }

  pub unsafe fn syscall3(nr: i64, a: i64, b: i64, c: i64) -> i64 {
    ret unsafe {
      asm(
        "syscall",
        inout("rax") nr,
        in("rdi") a,
        in("rsi") b,
        in("rdx") c,
        clobber("rcx", "r11", "memory"),
      )
    }
  }

  pub unsafe fn syscall4(nr: i64, a: i64, b: i64, c: i64, d: i64) -> i64 {
    ret unsafe {
      asm(
        "syscall",
        inout("rax") nr,
        in("rdi") a,
        in("rsi") b,
        in("rdx") c,
        in("r10") d,
        clobber("rcx", "r11", "memory"),
      )
    }
  }

  pub unsafe fn syscall5(nr: i64, a: i64, b: i64, c: i64, d: i64, e: i64) -> i64 {
    ret unsafe {
      asm(
        "syscall",
        inout("rax") nr,
        in("rdi") a,
        in("rsi") b,
        in("rdx") c,
        in("r10") d,
        in("r8") e,
        clobber("rcx", "r11", "memory"),
      )
    }
  }

  pub unsafe fn syscall6(nr: i64, a: i64, b: i64, c: i64, d: i64, e: i64, f: i64) -> i64 {
    ret unsafe {
      asm(
        "syscall",
        inout("rax") nr,
        in("rdi") a,
        in("rsi") b,
        in("rdx") c,
        in("r10") d,
        in("r8") e,
        in("r9") f,
        clobber("rcx", "r11", "memory"),
      )
    }
  }

  #[when(testing)] {
    fn assert(ok: bool, what: str) {
      if !ok {
        panic(what)
      }
    }

    #[test]
    fn getpid_is_positive() {
      assert(unsafe { syscall0(SYS_GETPID) } > 0, "the kernel names a process")
    }

    #[test]
    fn write_to_a_bad_descriptor_reports_ebadf() {
      bytes := "x"
      raw := str_bytes(bytes)
      buf := unsafe { slice_at(raw, 0) } as *u8
      n := unsafe { syscall3(SYS_WRITE, -1, buf as i64, 1) }
      assert(n == -9i64, "EBADF, negated by the kernel")
    }
  }
}

#[when(target.os == "linux" && target.arch == "riscv64")] {
  pub const SYS_READ: i64 := 63

  pub const SYS_WRITE: i64 := 64

  pub const SYS_FDATASYNC: i64 := 83

  pub const SYS_FSYNC: i64 := 82

  pub const SYS_LSEEK: i64 := 62

  pub const SYS_MMAP: i64 := 222

  pub const SYS_MUNMAP: i64 := 215

  pub const SYS_MSYNC: i64 := 227

  pub const SYS_CLOSE: i64 := 57

  pub const SYS_GETPID: i64 := 172

  pub const SYS_OPENAT: i64 := 56

  pub const SYS_MKDIRAT: i64 := 34

  pub const SYS_UNLINKAT: i64 := 35

  pub const SYS_RENAMEAT: i64 := 38

  pub const SYS_RENAMEAT2: i64 := 276

  pub const SYS_FTRUNCATE: i64 := 46

  pub const SYS_STATX: i64 := 291

  // The number rides in a7 and the result comes back in a0; the kernel
  // keeps every other register, so only memory is clobbered.
  pub unsafe fn syscall0(nr: i64) -> i64 {
    ret unsafe { asm("ecall", in("a7") nr, out("a0"), clobber("memory")) }
  }

  pub unsafe fn syscall1(nr: i64, a: i64) -> i64 {
    ret unsafe { asm("ecall", in("a7") nr, inout("a0") a, clobber("memory")) }
  }

  pub unsafe fn syscall2(nr: i64, a: i64, b: i64) -> i64 {
    ret unsafe { asm("ecall", in("a7") nr, inout("a0") a, in("a1") b, clobber("memory")) }
  }

  pub unsafe fn syscall3(nr: i64, a: i64, b: i64, c: i64) -> i64 {
    ret unsafe {
      asm("ecall", in("a7") nr, inout("a0") a, in("a1") b, in("a2") c, clobber("memory"))
    }
  }

  pub unsafe fn syscall4(nr: i64, a: i64, b: i64, c: i64, d: i64) -> i64 {
    ret unsafe {
      asm(
        "ecall",
        in("a7") nr,
        inout("a0") a,
        in("a1") b,
        in("a2") c,
        in("a3") d,
        clobber("memory"),
      )
    }
  }

  pub unsafe fn syscall5(nr: i64, a: i64, b: i64, c: i64, d: i64, e: i64) -> i64 {
    ret unsafe {
      asm(
        "ecall",
        in("a7") nr,
        inout("a0") a,
        in("a1") b,
        in("a2") c,
        in("a3") d,
        in("a4") e,
        clobber("memory"),
      )
    }
  }

  pub unsafe fn syscall6(nr: i64, a: i64, b: i64, c: i64, d: i64, e: i64, f: i64) -> i64 {
    ret unsafe {
      asm(
        "ecall",
        in("a7") nr,
        inout("a0") a,
        in("a1") b,
        in("a2") c,
        in("a3") d,
        in("a4") e,
        in("a5") f,
        clobber("memory"),
      )
    }
  }

  #[when(testing)] {
    fn assert(ok: bool, what: str) {
      if !ok {
        panic(what)
      }
    }

    #[test]
    fn getpid_is_positive() {
      assert(unsafe { syscall0(SYS_GETPID) } > 0, "the kernel names a process")
    }

    #[test]
    fn write_to_a_bad_descriptor_reports_ebadf() {
      bytes := "x"
      raw := str_bytes(bytes)
      buf := unsafe { slice_at(raw, 0) } as *u8
      n := unsafe { syscall3(SYS_WRITE, -1, buf as i64, 1) }
      assert(n == -9i64, "EBADF, negated by the kernel")
    }
  }
}

#[when(target.os == "linux" && target.arch == "aarch64")] {
  pub const SYS_READ: i64 := 63

  pub const SYS_WRITE: i64 := 64

  pub const SYS_FDATASYNC: i64 := 83

  pub const SYS_FSYNC: i64 := 82

  pub const SYS_LSEEK: i64 := 62

  pub const SYS_MMAP: i64 := 222

  pub const SYS_MUNMAP: i64 := 215

  pub const SYS_MSYNC: i64 := 227

  pub const SYS_CLOSE: i64 := 57

  pub const SYS_GETPID: i64 := 172

  pub const SYS_OPENAT: i64 := 56

  pub const SYS_MKDIRAT: i64 := 34

  pub const SYS_UNLINKAT: i64 := 35

  pub const SYS_RENAMEAT: i64 := 38

  pub const SYS_RENAMEAT2: i64 := 276

  pub const SYS_FTRUNCATE: i64 := 46

  pub const SYS_STATX: i64 := 291

  // The number rides in x8 and the result comes back in x0; the kernel
  // keeps every other register, so only memory is clobbered.
  pub unsafe fn syscall0(nr: i64) -> i64 {
    ret unsafe { asm("svc", in("x8") nr, out("x0"), clobber("memory")) }
  }

  pub unsafe fn syscall1(nr: i64, a: i64) -> i64 {
    ret unsafe { asm("svc", in("x8") nr, inout("x0") a, clobber("memory")) }
  }

  pub unsafe fn syscall2(nr: i64, a: i64, b: i64) -> i64 {
    ret unsafe { asm("svc", in("x8") nr, inout("x0") a, in("x1") b, clobber("memory")) }
  }

  pub unsafe fn syscall3(nr: i64, a: i64, b: i64, c: i64) -> i64 {
    ret unsafe { asm("svc", in("x8") nr, inout("x0") a, in("x1") b, in("x2") c, clobber("memory")) }
  }

  pub unsafe fn syscall4(nr: i64, a: i64, b: i64, c: i64, d: i64) -> i64 {
    ret unsafe {
      asm(
        "svc",
        in("x8") nr,
        inout("x0") a,
        in("x1") b,
        in("x2") c,
        in("x3") d,
        clobber("memory"),
      )
    }
  }

  pub unsafe fn syscall5(nr: i64, a: i64, b: i64, c: i64, d: i64, e: i64) -> i64 {
    ret unsafe {
      asm(
        "svc",
        in("x8") nr,
        inout("x0") a,
        in("x1") b,
        in("x2") c,
        in("x3") d,
        in("x4") e,
        clobber("memory"),
      )
    }
  }

  pub unsafe fn syscall6(nr: i64, a: i64, b: i64, c: i64, d: i64, e: i64, f: i64) -> i64 {
    ret unsafe {
      asm(
        "svc",
        in("x8") nr,
        inout("x0") a,
        in("x1") b,
        in("x2") c,
        in("x3") d,
        in("x4") e,
        in("x5") f,
        clobber("memory"),
      )
    }
  }

  #[when(testing)] {
    fn assert(ok: bool, what: str) {
      if !ok {
        panic(what)
      }
    }

    #[test]
    fn getpid_is_positive() {
      assert(unsafe { syscall0(SYS_GETPID) } > 0, "the kernel names a process")
    }

    #[test]
    fn write_to_a_bad_descriptor_reports_ebadf() {
      bytes := "x"
      raw := str_bytes(bytes)
      buf := unsafe { slice_at(raw, 0) } as *u8
      n := unsafe { syscall3(SYS_WRITE, -1, buf as i64, 1) }
      assert(n == -9i64, "EBADF, negated by the kernel")
    }
  }
}
