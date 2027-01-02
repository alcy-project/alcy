// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Files as memory: a mapping hands the caller the file's bytes where
// the kernel put them, for as long as the mapping lives. A mapping is
// a borrowed view with an operating-system lifetime, not a descriptor,
// which is why it lives here and not in `io`.
//
// A range the caller asks for is the contract: the offset is rounded
// down to the 64 KiB boundary every supported kernel maps on (the
// common multiple of the 4 KiB, 16 KiB, and 64 KiB pages Linux runs
// with and of the granularity Windows maps at), the length is clamped
// to the bytes the file actually holds past the offset, and an offset
// at or past the end maps nothing at all. What the caller sees is the
// bytes they named, whatever the kernel had to map to get there.

use std::core::num
use std::path::prelude::Path
use std::sys::error::OsError
use std::sys::error::from_errno

#[when(target.os == "windows")]
use std::sys::error::last_error

// The boundary every supported kernel maps on, in bytes: the common
// multiple of the page sizes the targets run with and of the
// granularity Windows requires a mapped offset to sit on.
const MAP_ALIGN: u64 := 65536u64

#[when(target.os == "linux" && target.arch == "x86_64")]
use std::arch::syscall::syscall1

#[when(target.os == "linux" && target.arch == "x86_64")]
use std::arch::syscall::syscall2

#[when(target.os == "linux" && target.arch == "x86_64")]
use std::arch::syscall::syscall3

#[when(target.os == "linux" && target.arch == "x86_64")]
use std::arch::syscall::syscall4

#[when(target.os == "linux" && target.arch == "x86_64")]
use std::arch::syscall::syscall6

#[when(target.os == "linux" && target.arch == "x86_64")]
use std::arch::syscall::SYS_CLOSE

#[when(target.os == "linux" && target.arch == "x86_64")]
use std::arch::syscall::SYS_LSEEK

#[when(target.os == "linux" && target.arch == "x86_64")]
use std::arch::syscall::SYS_MMAP

#[when(target.os == "linux" && target.arch == "x86_64")]
use std::arch::syscall::SYS_MSYNC

#[when(target.os == "linux" && target.arch == "x86_64")]
use std::arch::syscall::SYS_MUNMAP

#[when(target.os == "linux" && target.arch == "x86_64")]
use std::arch::syscall::SYS_OPENAT

#[when(target.os == "linux" && target.arch == "x86_64")]
use std::arch::syscall::MAP_PRIVATE

#[when(target.os == "linux" && target.arch == "x86_64")]
use std::arch::syscall::MAP_SHARED

#[when(target.os == "linux" && target.arch == "x86_64")]
use std::arch::syscall::MS_SYNC

#[when(target.os == "linux" && target.arch == "x86_64")]
use std::arch::syscall::PROT_READ

#[when(target.os == "linux" && target.arch == "x86_64")]
use std::arch::syscall::PROT_WRITE

#[when(target.os == "linux" && target.arch == "x86_64")]
use std::arch::syscall::SEEK_END

#[
  when(
    target.os == "linux" && (target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::syscall1

#[
  when(
    target.os == "linux" && (target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::syscall2

#[
  when(
    target.os == "linux" && (target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::syscall3

#[
  when(
    target.os == "linux" && (target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::syscall4

#[
  when(
    target.os == "linux" && (target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::syscall6

#[
  when(
    target.os == "linux" && (target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::SYS_CLOSE

#[
  when(
    target.os == "linux" && (target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::SYS_LSEEK

#[
  when(
    target.os == "linux" && (target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::SYS_MMAP

#[
  when(
    target.os == "linux" && (target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::SYS_MSYNC

#[
  when(
    target.os == "linux" && (target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::SYS_MUNMAP

#[
  when(
    target.os == "linux" && (target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::SYS_OPENAT

#[
  when(
    target.os == "linux" && (target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::MAP_PRIVATE

#[
  when(
    target.os == "linux" && (target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::MAP_SHARED

#[
  when(
    target.os == "linux" && (target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::MS_SYNC

#[
  when(
    target.os == "linux" && (target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::PROT_READ

#[
  when(
    target.os == "linux" && (target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::PROT_WRITE

#[
  when(
    target.os == "linux" && (target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::SEEK_END

// ---------------------------------------------------------------------------
// Linux: the mapping is a handful of calls the kernel answers
// directly. The descriptor goes away once the pages are mapped — the
// mapping owns the file from there.
// ---------------------------------------------------------------------------

#[when(target.os == "linux" && target.arch == "x86_64")]
pub struct Mmap {
  ptr: *u8,
  len: usize,
  // Where the mapping starts and how many bytes it holds, for the
  // unmap: the caller's range sits inside it at a known offset.
  base: usize,
  mapped: usize,
}

#[
  when(
    target.os == "linux" && (target.arch == "riscv64" || target.arch == "aarch64")
  )
]
pub struct Mmap {
  ptr: *u8,
  len: usize,
  base: usize,
  mapped: usize,
}

#[when(target.os == "linux" && target.arch == "x86_64")]
pub struct MmapMut {
  ptr: *mut u8,
  len: usize,
  base: usize,
  mapped: usize,
}

#[
  when(
    target.os == "linux" && (target.arch == "riscv64" || target.arch == "aarch64")
  )
]
pub struct MmapMut {
  ptr: *mut u8,
  len: usize,
  base: usize,
  mapped: usize,
}

#[when(target.os == "linux" && target.arch == "x86_64")]
impl Mmap {
  // The whole file, or the error that kept it from being mapped.
  pub fn map(path: &Path) -> Result<Mmap, OsError> {
    ret Mmap::map_range(path, 0u64, u64::MAX)
  }

  // The `len` bytes of the file that start at `offset`, clamped to
  // what the file holds past it. An offset at or past the end maps
  // nothing and answers an empty view.
  pub fn map_range(
    path: &Path,
    offset: u64,
    len: u64,
  ) -> Result<Mmap, OsError> {
    bytes := path.encoded_bytes()
    if bytes.len() >= 4096 {
      ret Result::Err(
        from_errno(36u32).or_panic("a mapped path is never too long")
      )
    }
    fd := unsafe { open_rd(bytes.as_slice()) }
    if fd < 0 {
      ret Result::Err(
        from_errno((0 - fd) as u32).or_panic("a reported errno is never zero")
      )
    }
    size := unsafe { syscall3(SYS_LSEEK, fd, 0i64, SEEK_END) }
    if size < 0 {
      _ := unsafe { syscall1(SYS_CLOSE, fd) }
      ret Result::Err(
        from_errno((0 - size) as u32).or_panic("a reported errno is never zero")
      )
    }
    // The bytes the file holds past the offset, and the caller's range
    // clamped to them. The arithmetic runs in the file's own unsigned
    // units: an offset of two to the sixty-third names an empty view,
    // not a negative count that wraps into one.
    size_u := size as u64
    mut avail := 0u64
    if offset < size_u {
      avail = size_u - offset
    }
    mut want := len
    if avail < want {
      want = avail
    }
    if want == 0u64 {
      _ := unsafe { syscall1(SYS_CLOSE, fd) }
      ret Result::Ok(
        Mmap {
          ptr: 0 as *u8,
          len: 0usize,
          base: 0usize,
          mapped: 0usize,
        }
      )
    }
    // The 64 KiB line the range's offset lands in, and the mapping
    // that covers the caller's bytes from there.
    skip := offset % MAP_ALIGN
    base := (offset - skip) as i64
    mapped := (want + skip) as i64
    addr := unsafe { syscall6(SYS_MMAP, 0i64, mapped, PROT_READ, MAP_PRIVATE, fd, base) }
    _ := unsafe { syscall1(SYS_CLOSE, fd) }
    if addr < 0 {
      ret Result::Err(
        from_errno((0 - addr) as u32).or_panic("a reported errno is never zero")
      )
    }
    ret Result::Ok(
      Mmap {
        ptr: (addr + skip as i64) as *u8,
        len: want as usize,
        base: addr as usize,
        mapped: mapped as usize,
      }
    )
  }

  pub fn as_slice(self: &Self) -> &[u8] {
    ret unsafe { slice_from_parts(&*(self.ptr), self.len) }
  }

  pub fn len(self: &Self) -> usize {
    ret self.len
  }

  fn drop(self: Self) {
    if self.mapped != 0usize {
      _ := unsafe { syscall2(SYS_MUNMAP, self.base as i64, self.mapped as i64) }
    }
  }
}

#[when(target.os == "linux" && target.arch == "x86_64")]
impl MmapMut {
  // The whole file, writable. The file has to exist: a mapping updates
  // bytes, and making a file is what the write calls are for.
  pub fn map(path: &Path) -> Result<MmapMut, OsError> {
    ret MmapMut::map_range(path, 0u64, u64::MAX)
  }

  pub fn map_range(
    path: &Path,
    offset: u64,
    len: u64,
  ) -> Result<MmapMut, OsError> {
    bytes := path.encoded_bytes()
    if bytes.len() >= 4096 {
      ret Result::Err(
        from_errno(36u32).or_panic("a mapped path is never too long")
      )
    }
    fd := unsafe { open_wr(bytes.as_slice()) }
    if fd < 0 {
      ret Result::Err(
        from_errno((0 - fd) as u32).or_panic("a reported errno is never zero")
      )
    }
    size := unsafe { syscall3(SYS_LSEEK, fd, 0i64, SEEK_END) }
    if size < 0 {
      _ := unsafe { syscall1(SYS_CLOSE, fd) }
      ret Result::Err(
        from_errno((0 - size) as u32).or_panic("a reported errno is never zero")
      )
    }
    mut avail := size - offset as i64
    if avail < 0 {
      avail = 0
    }
    mut want := len
    if avail as u64 < want {
      want = avail as u64
    }
    if want == 0u64 {
      _ := unsafe { syscall1(SYS_CLOSE, fd) }
      ret Result::Ok(
        MmapMut {
          ptr: 0 as *mut u8,
          len: 0usize,
          base: 0usize,
          mapped: 0usize,
        }
      )
    }
    skip := offset % MAP_ALIGN
    base := (offset - skip) as i64
    mapped := (want + skip) as i64
    addr := unsafe {
      syscall6(
        SYS_MMAP,
        0i64,
        mapped,
        PROT_READ | PROT_WRITE,
        MAP_SHARED,
        fd,
        base,
      )
    }
    _ := unsafe { syscall1(SYS_CLOSE, fd) }
    if addr < 0 {
      ret Result::Err(
        from_errno((0 - addr) as u32).or_panic("a reported errno is never zero")
      )
    }
    ret Result::Ok(
      MmapMut {
        ptr: (addr + skip as i64) as *mut u8,
        len: want as usize,
        base: addr as usize,
        mapped: mapped as usize,
      }
    )
  }

  pub fn as_slice(self: &Self) -> &[u8] {
    ret unsafe { slice_from_parts(&*(self.ptr as *u8), self.len) }
  }

  pub fn as_mut_slice(self: &mut Self) -> &mut [u8] {
    ret unsafe { slice_from_parts_mut(&mut *(self.ptr), self.len) }
  }

  pub fn len(self: &Self) -> usize {
    ret self.len
  }

  // The file owns the bytes the mapping changed, now: the kernel is
  // asked to write the mapped pages back before this call answers.
  pub fn flush(self: &Self) -> Result<(), OsError> {
    if self.mapped != 0usize {
      n := unsafe { syscall3(SYS_MSYNC, self.base as i64, self.mapped as i64, MS_SYNC) }
      if n < 0 {
        ret Result::Err(
          from_errno((0 - n) as u32).or_panic("a reported errno is never zero")
        )
      }
    }
    ret Result::Ok(())
  }

  fn drop(self: Self) {
    if self.mapped != 0usize {
      _ := unsafe { syscall2(SYS_MUNMAP, self.base as i64, self.mapped as i64) }
    }
  }
}

#[
  when(
    target.os == "linux" && (target.arch == "riscv64" || target.arch == "aarch64")
  )
]
impl Mmap {
  // The whole file, or the error that kept it from being mapped.
  pub fn map(path: &Path) -> Result<Mmap, OsError> {
    ret Mmap::map_range(path, 0u64, u64::MAX)
  }

  // The `len` bytes of the file that start at `offset`, clamped to
  // what the file holds past it. An offset at or past the end maps
  // nothing and answers an empty view.
  pub fn map_range(
    path: &Path,
    offset: u64,
    len: u64,
  ) -> Result<Mmap, OsError> {
    bytes := path.encoded_bytes()
    if bytes.len() >= 4096 {
      ret Result::Err(
        from_errno(36u32).or_panic("a mapped path is never too long")
      )
    }
    fd := unsafe { open_rd(bytes.as_slice()) }
    if fd < 0 {
      ret Result::Err(
        from_errno((0 - fd) as u32).or_panic("a reported errno is never zero")
      )
    }
    size := unsafe { syscall3(SYS_LSEEK, fd, 0i64, SEEK_END) }
    if size < 0 {
      _ := unsafe { syscall1(SYS_CLOSE, fd) }
      ret Result::Err(
        from_errno((0 - size) as u32).or_panic("a reported errno is never zero")
      )
    }
    // The bytes the file holds past the offset, and the caller's range
    // clamped to them. The arithmetic runs in the file's own unsigned
    // units: an offset of two to the sixty-third names an empty view,
    // not a negative count that wraps into one.
    size_u := size as u64
    mut avail := 0u64
    if offset < size_u {
      avail = size_u - offset
    }
    mut want := len
    if avail < want {
      want = avail
    }
    if want == 0u64 {
      _ := unsafe { syscall1(SYS_CLOSE, fd) }
      ret Result::Ok(
        Mmap {
          ptr: 0 as *u8,
          len: 0usize,
          base: 0usize,
          mapped: 0usize,
        }
      )
    }
    // The 64 KiB line the range's offset lands in, and the mapping
    // that covers the caller's bytes from there.
    skip := offset % MAP_ALIGN
    base := (offset - skip) as i64
    mapped := (want + skip) as i64
    addr := unsafe { syscall6(SYS_MMAP, 0i64, mapped, PROT_READ, MAP_PRIVATE, fd, base) }
    _ := unsafe { syscall1(SYS_CLOSE, fd) }
    if addr < 0 {
      ret Result::Err(
        from_errno((0 - addr) as u32).or_panic("a reported errno is never zero")
      )
    }
    ret Result::Ok(
      Mmap {
        ptr: (addr + skip as i64) as *u8,
        len: want as usize,
        base: addr as usize,
        mapped: mapped as usize,
      }
    )
  }

  pub fn as_slice(self: &Self) -> &[u8] {
    ret unsafe { slice_from_parts(&*(self.ptr), self.len) }
  }

  pub fn len(self: &Self) -> usize {
    ret self.len
  }

  fn drop(self: Self) {
    if self.mapped != 0usize {
      _ := unsafe { syscall2(SYS_MUNMAP, self.base as i64, self.mapped as i64) }
    }
  }
}

#[
  when(
    target.os == "linux" && (target.arch == "riscv64" || target.arch == "aarch64")
  )
]
impl MmapMut {
  // The whole file, writable. The file has to exist: a mapping updates
  // bytes, and making a file is what the write calls are for.
  pub fn map(path: &Path) -> Result<MmapMut, OsError> {
    ret MmapMut::map_range(path, 0u64, u64::MAX)
  }

  pub fn map_range(
    path: &Path,
    offset: u64,
    len: u64,
  ) -> Result<MmapMut, OsError> {
    bytes := path.encoded_bytes()
    if bytes.len() >= 4096 {
      ret Result::Err(
        from_errno(36u32).or_panic("a mapped path is never too long")
      )
    }
    fd := unsafe { open_wr(bytes.as_slice()) }
    if fd < 0 {
      ret Result::Err(
        from_errno((0 - fd) as u32).or_panic("a reported errno is never zero")
      )
    }
    size := unsafe { syscall3(SYS_LSEEK, fd, 0i64, SEEK_END) }
    if size < 0 {
      _ := unsafe { syscall1(SYS_CLOSE, fd) }
      ret Result::Err(
        from_errno((0 - size) as u32).or_panic("a reported errno is never zero")
      )
    }
    mut avail := size - offset as i64
    if avail < 0 {
      avail = 0
    }
    mut want := len
    if avail as u64 < want {
      want = avail as u64
    }
    if want == 0u64 {
      _ := unsafe { syscall1(SYS_CLOSE, fd) }
      ret Result::Ok(
        MmapMut {
          ptr: 0 as *mut u8,
          len: 0usize,
          base: 0usize,
          mapped: 0usize,
        }
      )
    }
    skip := offset % MAP_ALIGN
    base := (offset - skip) as i64
    mapped := (want + skip) as i64
    addr := unsafe {
      syscall6(
        SYS_MMAP,
        0i64,
        mapped,
        PROT_READ | PROT_WRITE,
        MAP_SHARED,
        fd,
        base,
      )
    }
    _ := unsafe { syscall1(SYS_CLOSE, fd) }
    if addr < 0 {
      ret Result::Err(
        from_errno((0 - addr) as u32).or_panic("a reported errno is never zero")
      )
    }
    ret Result::Ok(
      MmapMut {
        ptr: (addr + skip as i64) as *mut u8,
        len: want as usize,
        base: addr as usize,
        mapped: mapped as usize,
      }
    )
  }

  pub fn as_slice(self: &Self) -> &[u8] {
    ret unsafe { slice_from_parts(&*(self.ptr as *u8), self.len) }
  }

  pub fn as_mut_slice(self: &mut Self) -> &mut [u8] {
    ret unsafe { slice_from_parts_mut(&mut *(self.ptr), self.len) }
  }

  pub fn len(self: &Self) -> usize {
    ret self.len
  }

  // The file owns the bytes the mapping changed, now: the kernel is
  // asked to write the mapped pages back before this call answers.
  pub fn flush(self: &Self) -> Result<(), OsError> {
    if self.mapped != 0usize {
      n := unsafe { syscall3(SYS_MSYNC, self.base as i64, self.mapped as i64, MS_SYNC) }
      if n < 0 {
        ret Result::Err(
          from_errno((0 - n) as u32).or_panic("a reported errno is never zero")
        )
      }
    }
    ret Result::Ok(())
  }

  fn drop(self: Self) {
    if self.mapped != 0usize {
      _ := unsafe { syscall2(SYS_MUNMAP, self.base as i64, self.mapped as i64) }
    }
  }
}

// The NUL-terminated spelling an open call reads: the caller's bytes
// and one zero byte.
fn c_name(bytes: &[u8]) -> Vec<u8> {
  mut cpath := Vec::<u8>::with_capacity(bytes.len() + 1)
  mut at := 0usize
  while at < bytes.len() {
    cpath.push(bytes[at])
    at = at + 1
  }
  cpath.push(0u8)
  ret cpath
}

#[when(target.os == "linux" && target.arch == "x86_64")]
unsafe fn open_rd(bytes: &[u8]) -> i64 {
  mut cpath := c_name(bytes)
  name := unsafe { slice_at_mut(cpath.as_mut_slice(), 0) } as *u8
  ret unsafe { syscall4(SYS_OPENAT, -100i64, name as i64, 0i64, 0i64) }
}

#[
  when(
    target.os == "linux" && (target.arch == "riscv64" || target.arch == "aarch64")
  )
]
unsafe fn open_rd(bytes: &[u8]) -> i64 {
  mut cpath := c_name(bytes)
  name := unsafe { slice_at_mut(cpath.as_mut_slice(), 0) } as *u8
  ret unsafe { syscall4(SYS_OPENAT, -100i64, name as i64, 0i64, 0i64) }
}

#[when(target.os == "linux" && target.arch == "x86_64")]
unsafe fn open_wr(bytes: &[u8]) -> i64 {
  mut cpath := c_name(bytes)
  name := unsafe { slice_at_mut(cpath.as_mut_slice(), 0) } as *u8
  ret unsafe { syscall4(SYS_OPENAT, -100i64, name as i64, 2i64, 0i64) }
}

#[
  when(
    target.os == "linux" && (target.arch == "riscv64" || target.arch == "aarch64")
  )
]
unsafe fn open_wr(bytes: &[u8]) -> i64 {
  mut cpath := c_name(bytes)
  name := unsafe { slice_at_mut(cpath.as_mut_slice(), 0) } as *u8
  ret unsafe { syscall4(SYS_OPENAT, -100i64, name as i64, 2i64, 0i64) }
}

// ---------------------------------------------------------------------------
// Darwin: the same handful of calls through the C library, which is
// the only surface the system sanctions. The descriptor goes away once
// the pages are mapped, the way the Linux mapping's does, and the
// errno is the thread's own, read right after the call that failed.
// ---------------------------------------------------------------------------

#[when(target.os == "darwin")]
extern "C" {
  fn open(path: *u8, flags: i32, mode: i32) -> i32

  fn close(fd: i32) -> i32

  fn lseek(fd: i32, offset: i64, whence: i32) -> i64

  fn mmap(addr: *u8, len: usize, prot: i32, flags: i32, fd: i32, offset: i64) -> i64

  fn munmap(addr: *u8, len: usize) -> i32

  fn msync(addr: *u8, len: usize, flags: i32) -> i32
}

#[when(target.os == "darwin")]
use std::sys::error::errno

// The flags the C library spells, in the numbers the system keeps.
#[when(target.os == "darwin")]
const DARWIN_O_RDONLY: i32 := 0

#[when(target.os == "darwin")]
const DARWIN_O_RDWR: i32 := 1

#[when(target.os == "darwin")]
const DARWIN_SEEK_END: i32 := 2

#[when(target.os == "darwin")]
const DARWIN_PROT_READ: i32 := 1

#[when(target.os == "darwin")]
const DARWIN_PROT_WRITE: i32 := 2

#[when(target.os == "darwin")]
const DARWIN_MAP_PRIVATE: i32 := 2

#[when(target.os == "darwin")]
const DARWIN_MAP_SHARED: i32 := 1

// The flush that waits for the drive, not the kernel's cache: the
// number here is the system's own, not the Linux one.
#[when(target.os == "darwin")]
const DARWIN_MS_SYNC: i32 := 16

// The error the call just reported, read before anything else can
// replace it.
#[when(target.os == "darwin")]
fn darwin_reported() -> OsError {
  ret from_errno(unsafe { errno() } as u32).or_panic("a reported errno is never zero")
}

#[when(target.os == "darwin")]
unsafe fn darwin_open(bytes: &[u8], flags: i32) -> i32 {
  mut cpath := c_name(bytes)
  name := unsafe { slice_at_mut(cpath.as_mut_slice(), 0) } as *u8
  ret unsafe { open(name, flags, 0) }
}

#[when(target.os == "darwin")]
pub struct Mmap {
  ptr: *u8,
  len: usize,
  // Where the mapping starts and how many bytes it holds, for the
  // unmap: the caller's range sits inside it at a known offset.
  base: usize,
  mapped: usize,
}

#[when(target.os == "darwin")]
pub struct MmapMut {
  ptr: *mut u8,
  len: usize,
  base: usize,
  mapped: usize,
}

#[when(target.os == "darwin")]
impl Mmap {
  // The whole file, or the error that kept it from being mapped.
  pub fn map(path: &Path) -> Result<Mmap, OsError> {
    ret Mmap::map_range(path, 0u64, u64::MAX)
  }

  // The `len` bytes of the file that start at `offset`, clamped to
  // what the file holds past it. An offset at or past the end maps
  // nothing and answers an empty view.
  pub fn map_range(
    path: &Path,
    offset: u64,
    len: u64,
  ) -> Result<Mmap, OsError> {
    bytes := path.encoded_bytes()
    fd := unsafe { darwin_open(bytes.as_slice(), DARWIN_O_RDONLY) }
    if fd < 0 {
      ret Result::Err(darwin_reported())
    }
    size := unsafe { lseek(fd, 0i64, DARWIN_SEEK_END) }
    if size < 0 {
      _ := unsafe { close(fd) }
      ret Result::Err(darwin_reported())
    }
    // The bytes the file holds past the offset, and the caller's range
    // clamped to them. The arithmetic runs in the file's own unsigned
    // units: an offset of two to the sixty-third names an empty view,
    // not a negative count that wraps into one.
    size_u := size as u64
    mut avail := 0u64
    if offset < size_u {
      avail = size_u - offset
    }
    mut want := len
    if avail < want {
      want = avail
    }
    if want == 0u64 {
      _ := unsafe { close(fd) }
      ret Result::Ok(
        Mmap {
          ptr: 0 as *u8,
          len: 0usize,
          base: 0usize,
          mapped: 0usize,
        }
      )
    }
    // The 64 KiB line the range's offset lands in, and the mapping
    // that covers the caller's bytes from there. The line covers every
    // page the system maps on, 16 KiB included.
    skip := offset % MAP_ALIGN
    base := (offset - skip) as i64
    mapped := (want + skip) as i64
    addr := unsafe {
      mmap(0 as *u8, mapped as usize, DARWIN_PROT_READ, DARWIN_MAP_PRIVATE, fd, base)
    }
    _ := unsafe { close(fd) }
    if addr < 0 {
      ret Result::Err(darwin_reported())
    }
    ret Result::Ok(
      Mmap {
        ptr: (addr + skip as i64) as *u8,
        len: want as usize,
        base: addr as usize,
        mapped: mapped as usize,
      }
    )
  }

  pub fn as_slice(self: &Self) -> &[u8] {
    ret unsafe { slice_from_parts(&*(self.ptr), self.len) }
  }

  pub fn len(self: &Self) -> usize {
    ret self.len
  }

  fn drop(self: Self) {
    if self.mapped != 0usize {
      _ := unsafe { munmap(self.base as *u8, self.mapped) }
    }
  }
}

#[when(target.os == "darwin")]
impl MmapMut {
  // The whole file, writable. The file has to exist: a mapping updates
  // bytes, and making a file is what the write calls are for.
  pub fn map(path: &Path) -> Result<MmapMut, OsError> {
    ret MmapMut::map_range(path, 0u64, u64::MAX)
  }

  pub fn map_range(
    path: &Path,
    offset: u64,
    len: u64,
  ) -> Result<MmapMut, OsError> {
    bytes := path.encoded_bytes()
    fd := unsafe { darwin_open(bytes.as_slice(), DARWIN_O_RDWR) }
    if fd < 0 {
      ret Result::Err(darwin_reported())
    }
    size := unsafe { lseek(fd, 0i64, DARWIN_SEEK_END) }
    if size < 0 {
      _ := unsafe { close(fd) }
      ret Result::Err(darwin_reported())
    }
    mut avail := size - offset as i64
    if avail < 0 {
      avail = 0
    }
    mut want := len
    if avail as u64 < want {
      want = avail as u64
    }
    if want == 0u64 {
      _ := unsafe { close(fd) }
      ret Result::Ok(
        MmapMut {
          ptr: 0 as *mut u8,
          len: 0usize,
          base: 0usize,
          mapped: 0usize,
        }
      )
    }
    skip := offset % MAP_ALIGN
    base := (offset - skip) as i64
    mapped := (want + skip) as i64
    addr := unsafe {
      mmap(
        0 as *u8,
        mapped as usize,
        DARWIN_PROT_READ + DARWIN_PROT_WRITE,
        DARWIN_MAP_SHARED,
        fd,
        base,
      )
    }
    _ := unsafe { close(fd) }
    if addr < 0 {
      ret Result::Err(darwin_reported())
    }
    ret Result::Ok(
      MmapMut {
        ptr: (addr + skip as i64) as *mut u8,
        len: want as usize,
        base: addr as usize,
        mapped: mapped as usize,
      }
    )
  }

  pub fn as_slice(self: &Self) -> &[u8] {
    ret unsafe { slice_from_parts(&*(self.ptr as *u8), self.len) }
  }

  pub fn as_mut_slice(self: &mut Self) -> &mut [u8] {
    ret unsafe { slice_from_parts_mut(&mut *(self.ptr), self.len) }
  }

  pub fn len(self: &Self) -> usize {
    ret self.len
  }

  // The file owns the bytes the mapping changed, now: the kernel is
  // asked to write the mapped pages back before this call answers.
  pub fn flush(self: &Self) -> Result<(), OsError> {
    if self.mapped != 0usize {
      n := unsafe { msync(self.base as *u8, self.mapped, DARWIN_MS_SYNC) }
      if n != 0 {
        ret Result::Err(darwin_reported())
      }
    }
    ret Result::Ok(())
  }

  fn drop(self: Self) {
    if self.mapped != 0usize {
      _ := unsafe { munmap(self.base as *u8, self.mapped) }
    }
  }
}

// ---------------------------------------------------------------------------
// Windows: a file maps through an object the kernel keeps for it. The
// calls are kernel32's own, declared the way a foreign interface is;
// the linker resolves them against the import library every Windows
// build links.
// ---------------------------------------------------------------------------

#[when(target.os == "windows")]
extern "C" {
  fn CreateFileW(
    name: *u16,
    access: u32,
    share: u32,
    security: *u8,
    disposition: u32,
    attributes: u32,
    template: *u8,
  ) ->
    *u8

  fn GetFileSizeEx(file: *u8, size: *mut i64) -> i32

  fn CreateFileMappingW(
    file: *u8,
    security: *u8,
    protect: u32,
    max_high: u32,
    max_low: u32,
    name: *u8,
  ) ->
    *u8

  fn MapViewOfFile(
    mapping: *u8,
    access: u32,
    offset_high: u32,
    offset_low: u32,
    bytes: usize,
  ) ->
    *u8

  fn FlushViewOfFile(addr: *u8, bytes: usize) -> i32

  fn FlushFileBuffers(file: *u8) -> i32

  fn UnmapViewOfFile(addr: *u8) -> i32

  fn CloseHandle(handle: *u8) -> i32
}

#[when(target.os == "windows")]
pub struct Mmap {
  view: *u8,
  len: usize,
  // The kernel object the view came from; the view dies with it.
  mapping: *u8,
}

#[when(target.os == "windows")]
pub struct MmapMut {
  view: *mut u8,
  len: usize,
  mapping: *u8,
  // The file's own handle, which the flush that makes the pages
  // durable walks after the view is flushed.
  file: *u8,
}

// The access the object and its view carry, and where a failed call
// reports it.
const GENERIC_READ: u32 := 2147483648u32
const GENERIC_WRITE: u32 := 1073741824u32
const FILE_SHARE_READ_WRITE: u32 := 3u32
const OPEN_EXISTING: u32 := 3u32
const FILE_ATTRIBUTE_NORMAL: u32 := 128u32
const PAGE_READONLY: u32 := 2u32
const PAGE_READWRITE: u32 := 4u32
const FILE_MAP_READ: u32 := 4u32
const FILE_MAP_WRITE: u32 := 2u32

#[when(target.os == "windows")]
fn reported_error() -> OsError {
  ret from_errno(last_error())
    .or_panic(
      "a failed call reports an error",
    )
}

#[when(target.os == "windows")]
fn open_file(path: &Path, write: bool) -> Result<*u8, OsError> {
  // The path is already the wide units the call reads; a copy adds
  // the zero that ends it.
  mut name := Vec::<u16>::from_slice(path.as_wide())
  name.push(0u16)
  mut access := GENERIC_READ
  if write {
    access = GENERIC_READ | GENERIC_WRITE
  }
  file := unsafe {
    CreateFileW(
      unsafe { slice_at_mut(name.as_mut_slice(), 0) } as *u16,
      access,
      FILE_SHARE_READ_WRITE,
      0 as *u8,
      OPEN_EXISTING,
      FILE_ATTRIBUTE_NORMAL,
      0 as *u8,
    )
  }
  // The refused open answers the all-ones handle, not a null one.
  if file == usize::MAX as *u8 {
    ret Result::Err(reported_error())
  }
  ret Result::Ok(file)
}

#[when(target.os == "windows")]
impl Mmap {
  pub fn map(path: &Path) -> Result<Mmap, OsError> {
    ret Mmap::map_range(path, 0u64, u64::MAX)
  }

  pub fn map_range(
    path: &Path,
    offset: u64,
    len: u64,
  ) -> Result<Mmap, OsError> {
    unsafe {
      match open_file(path, false) {
        Result::Ok(file) => {
          mut size := 0i64
          if GetFileSizeEx(file, &mut size as *mut i64) == 0 {
            _ := CloseHandle(file)
            ret Result::Err(reported_error())
          }
          size_u := size as u64
          mut avail := 0u64
          if offset < size_u {
            avail = size_u - offset
          }
          mut want := len
          if avail < want {
            want = avail
          }
          if want == 0u64 {
            _ := CloseHandle(file)
            ret Result::Ok(
              Mmap {
                view: 0 as *u8,
                len: 0usize,
                mapping: 0 as *u8,
              }
            )
          }
          // The line the range's offset lands in, in the units the
          // mapping call splits it into.
          skip := offset % MAP_ALIGN
          base := offset - skip
          end := base + skip + want
          mapping :=
            CreateFileMappingW(
              file,
              0 as *u8,
              PAGE_READONLY,
              (end >> 32) as u32,
              end as u32,
              0 as *u8,
            )
          if mapping == 0 as *u8 {
            _ := CloseHandle(file)
            ret Result::Err(reported_error())
          }
          view :=
            MapViewOfFile(
              mapping,
              FILE_MAP_READ,
              (base >> 32) as u32,
              base as u32,
              0usize,
            )
          if view == 0 as *u8 {
            _ := CloseHandle(mapping)
            _ := CloseHandle(file)
            ret Result::Err(reported_error())
          }
          // The file lives in the object the view came from; the handle
          // that opened it has said its piece.
          _ := CloseHandle(file)
          ret Result::Ok(
            Mmap {
              view: unsafe { ptr_offset(view, skip as isize) },
              len: want as usize,
              mapping: mapping,
            }
          )
        }
        Result::Err(e) => ret Result::Err(e),
      }
    }
  }

  pub fn as_slice(self: &Self) -> &[u8] {
    ret unsafe { slice_from_parts(&*(self.view), self.len) }
  }

  pub fn len(self: &Self) -> usize {
    ret self.len
  }

  fn drop(self: Self) {
    unsafe {
      if self.view != 0 as *u8 {
        _ := UnmapViewOfFile(self.view)
      }
      if self.mapping != 0 as *u8 {
        _ := CloseHandle(self.mapping)
      }
    }
  }
}

#[when(target.os == "windows")]
impl MmapMut {
  pub fn map(path: &Path) -> Result<MmapMut, OsError> {
    ret MmapMut::map_range(path, 0u64, u64::MAX)
  }

  pub fn map_range(
    path: &Path,
    offset: u64,
    len: u64,
  ) -> Result<MmapMut, OsError> {
    unsafe {
      match open_file(path, true) {
        Result::Ok(file) => {
          mut size := 0i64
          if GetFileSizeEx(file, &mut size as *mut i64) == 0 {
            _ := CloseHandle(file)
            ret Result::Err(reported_error())
          }
          size_u := size as u64
          mut avail := 0u64
          if offset < size_u {
            avail = size_u - offset
          }
          mut want := len
          if avail < want {
            want = avail
          }
          if want == 0u64 {
            _ := CloseHandle(file)
            ret Result::Ok(
              MmapMut {
                view: 0 as *mut u8,
                len: 0usize,
                mapping: 0 as *u8,
                file: 0 as *u8,
              }
            )
          }
          skip := offset % MAP_ALIGN
          base := offset - skip
          end := base + skip + want
          mapping :=
            CreateFileMappingW(
              file,
              0 as *u8,
              PAGE_READWRITE,
              (end >> 32) as u32,
              end as u32,
              0 as *u8,
            )
          if mapping == 0 as *u8 {
            _ := CloseHandle(file)
            ret Result::Err(reported_error())
          }
          view :=
            MapViewOfFile(
              mapping,
              FILE_MAP_WRITE,
              (base >> 32) as u32,
              base as u32,
              0usize,
            )
          if view == 0 as *u8 {
            _ := CloseHandle(mapping)
            _ := CloseHandle(file)
            ret Result::Err(reported_error())
          }
          ret Result::Ok(
            MmapMut {
              view: unsafe { ptr_offset_mut(view as *mut u8, skip as isize) },
              len: want as usize,
              mapping: mapping,
              file: file,
            }
          )
        }
        Result::Err(e) => ret Result::Err(e),
      }
    }
  }

  pub fn as_slice(self: &Self) -> &[u8] {
    ret unsafe { slice_from_parts(&*(self.view as *u8), self.len) }
  }

  pub fn as_mut_slice(self: &mut Self) -> &mut [u8] {
    ret unsafe { slice_from_parts_mut(&mut *(self.view), self.len) }
  }

  pub fn len(self: &Self) -> usize {
    ret self.len
  }

  // The view's pages go to the file, and the file's own buffers go to
  // it: the flush is durable when this call answers.
  pub fn flush(self: &Self) -> Result<(), OsError> {
    unsafe {
      if self.view != 0 as *mut u8 {
        if FlushViewOfFile(self.view, 0usize) == 0 {
          ret Result::Err(reported_error())
        }
        if FlushFileBuffers(self.file) == 0 {
          ret Result::Err(reported_error())
        }
      }
      ret Result::Ok(())
    }
  }

  fn drop(self: Self) {
    unsafe {
      if self.view != 0 as *mut u8 {
        _ := UnmapViewOfFile(self.view)
      }
      if self.mapping != 0 as *u8 {
        _ := CloseHandle(self.mapping)
      }
      if self.file != 0 as *u8 {
        _ := CloseHandle(self.file)
      }
    }
  }
}

// ---------------------------------------------------------------------------
// Everything else: the targets without a mapping implementation.
// ---------------------------------------------------------------------------

#[
  when(
    target
      .os !=
      "windows" &&
      target
      .os !=
      "darwin" &&
      !(
        target
          .os ==
          "linux" &&
          (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
      )
  )
]
pub struct Mmap {
  len: usize,
}

#[
  when(
    target
      .os !=
      "windows" &&
      target
      .os !=
      "darwin" &&
      !(
        target
          .os ==
          "linux" &&
          (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
      )
  )
]
pub struct MmapMut {
  len: usize,
}

#[
  when(
    target
      .os !=
      "windows" &&
      target
      .os !=
      "darwin" &&
      !(
        target
          .os ==
          "linux" &&
          (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
      )
  )
]
impl Mmap {
  pub fn map(path: &Path) -> Result<Mmap, OsError> {
    _ := path
    panic("mmap is not implemented for this target yet")
  }

  pub fn map_range(
    path: &Path,
    offset: u64,
    len: u64,
  ) -> Result<Mmap, OsError> {
    _ := path
    _ := offset
    _ := len
    panic("mmap is not implemented for this target yet")
  }

  pub fn as_slice(self: &Self) -> &[u8] {
    _ := self
    panic("mmap is not implemented for this target yet")
  }

  pub fn len(self: &Self) -> usize {
    _ := self
    panic("mmap is not implemented for this target yet")
  }

  fn drop(self: Self) {}
}

#[
  when(
    target
      .os !=
      "windows" &&
      target
      .os !=
      "darwin" &&
      !(
        target
          .os ==
          "linux" &&
          (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
      )
  )
]
impl MmapMut {
  pub fn map(path: &Path) -> Result<MmapMut, OsError> {
    _ := path
    panic("mmap is not implemented for this target yet")
  }

  pub fn map_range(
    path: &Path,
    offset: u64,
    len: u64,
  ) -> Result<MmapMut, OsError> {
    _ := path
    _ := offset
    _ := len
    panic("mmap is not implemented for this target yet")
  }

  pub fn as_slice(self: &Self) -> &[u8] {
    _ := self
    panic("mmap is not implemented for this target yet")
  }

  pub fn as_mut_slice(self: &mut Self) -> &mut [u8] {
    _ := self
    panic("mmap is not implemented for this target yet")
  }

  pub fn len(self: &Self) -> usize {
    _ := self
    panic("mmap is not implemented for this target yet")
  }

  pub fn flush(self: &Self) -> Result<(), OsError> {
    panic("mmap is not implemented for this target yet")
  }

  fn drop(self: Self) {}
}
