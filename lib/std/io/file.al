// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// `alcy/std/io`: reading and writing whole files. The path is the
// platform's own spelling, and the path is not interpreted.
//
// Linux on x86_64, riscv64 and aarch64 reads and writes through the `arch`
// package's syscall wrappers, hosted or not, and reports the
// kernel's negated errno through `OsError`. Every other target gets
// the same API with bodies that report the gap and stop; the extern
// "C" route for those is a separate piece of work.

use path::prelude::Path
use sys::error::from_errno

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use arch::syscall::AT_FDCWD

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use arch::syscall::O_CREAT

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use arch::syscall::O_RDONLY

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use arch::syscall::O_TRUNC

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use arch::syscall::O_WRONLY

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use arch::syscall::SYS_CLOSE

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use arch::syscall::SYS_OPENAT

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use arch::syscall::SYS_READ

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use arch::syscall::SYS_WRITE

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use arch::syscall::syscall1

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use arch::syscall::syscall3

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use arch::syscall::syscall4

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
] {
  const READ_CHUNK: usize := 4096

  // A path at or past the kernel's own limit gets skipped out early.
  const ENAMETOOLONG: i64 := -36

  const EINTR: i64 := -4

  unsafe fn open_at(path: &[u8], flags: i64, mode: i64) -> i64 {
    mut cpath := Vec::<u8>::with_capacity(path.len() + 1)
    mut at := 0usize
    while at < path.len() {
      cpath.push(path[at])
      at = at + 1
    }
    cpath.push(0u8)
    buf := cpath.as_mut_slice()
    name := unsafe { slice_at_mut(buf, 0) } as *mut u8
    ret unsafe { syscall4(SYS_OPENAT, AT_FDCWD, name as i64, flags, mode) }
  }

  fn close_fd(fd: i64) {
    // The kernel answers an error closing a write-side descriptor, but
    // there is nothing left to report it to at this point; the bytes
    // were already counted.
    _ := unsafe { syscall1(SYS_CLOSE, fd) }
  }

  fn read_all(fd: i64) -> Result<Vec<u8>, OsError> {
    mut out := Vec::<u8>::new()
    loop {
      if out.capacity() == out.len() {
        out.reserve(READ_CHUNK)
      }
      spare := unsafe { out.spare_capacity_mut() }
      target := unsafe { slice_at_mut(spare, 0) } as *mut u8
      n := unsafe { syscall3(SYS_READ, fd, target as i64, spare.len() as i64) }
      if n == EINTR {
        continue
      }
      if n < 0 {
        ret Result::Err(from_errno((0 - n) as u32).or_panic("a reported errno is never zero"))
      }
      if n == 0 {
        ret Result::Ok(out)
      }
      unsafe { out.set_len(out.len() + n as usize) }
    }
  }

  fn write_all(fd: i64, bytes: &[u8]) -> Result<usize, OsError> {
    total := bytes.len()
    if total == 0 {
      ret Result::Ok(0)
    }
    base := unsafe { slice_at(bytes, 0) } as *u8
    mut written := 0usize
    while written < total {
      mut count := READ_CHUNK
      if total - written < count {
        count = total - written
      }
      at := unsafe { ptr_offset(base, written as isize) } as i64
      n := unsafe { syscall3(SYS_WRITE, fd, at, count as i64) }
      if n == EINTR {
        continue
      }
      if n < 0 {
        ret Result::Err(from_errno((0 - n) as u32).or_panic("a reported errno is never zero"))
      }
      if n == 0 {
        // A zero-length accept of bytes the descriptor was given is a
        // hang waiting to happen; report it instead.
        ret Result::Err(from_errno(5).or_panic("a reported errno is never zero"))
      }
      written = written + n as usize
    }
    ret Result::Ok(written)
  }

  // The whole file at `path` as bytes, or the error that kept it from
  // being read.
  pub fn read_file_bytes(path: &Path) -> Result<Vec<u8>, OsError> {
    bytes := path.encoded_bytes()
    if bytes.len() >= 4096 {
      ret Result::Err(
        from_errno((0 - ENAMETOOLONG) as u32).or_panic("a reported errno is never zero")
      )
    }
    fd := unsafe { open_at(bytes.as_slice(), O_RDONLY, 0) }
    if fd < 0 {
      ret Result::Err(from_errno((0 - fd) as u32).or_panic("a reported errno is never zero"))
    }
    result := read_all(fd)
    close_fd(fd)
    ret result
  }

  // Writes `contents` to the file at `path`, answering the bytes
  // written. An existing file is truncated.
  pub fn write_file_str(path: &Path, contents: str) -> Result<usize, OsError> {
    bytes := str_bytes(contents)
    ret write_file_bytes_parts(path, bytes)
  }

  // Writes `data` to the file at `path`, answering the bytes written.
  // An existing file is truncated, and the bytes need not be well-formed
  // text.
  pub fn write_file_bytes(path: &Path, data: &[u8]) -> Result<usize, OsError> {
    ret write_file_bytes_parts(path, data)
  }

  fn write_file_bytes_parts(path: &Path, bytes: &[u8]) -> Result<usize, OsError> {
    encoded := path.encoded_bytes()
    if encoded.len() >= 4096 {
      ret Result::Err(
        from_errno((0 - ENAMETOOLONG) as u32).or_panic("a reported errno is never zero")
      )
    }
    fd := unsafe { open_at(encoded.as_slice(), O_WRONLY + O_CREAT + O_TRUNC, 420) } // 0644
    if fd < 0 {
      ret Result::Err(from_errno((0 - fd) as u32).or_panic("a reported errno is never zero"))
    }
    result := write_all(fd, bytes)
    close_fd(fd)
    ret result
  }
}

#[
  when(
    !(
      target
        .os ==
        "linux" &&
        (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
    )
  )
] {
  pub fn read_file_bytes(path: &Path) -> Result<Vec<u8>, OsError> {
    _ := path
    panic("file io is not implemented for this target yet")
  }

  // Writes `contents` to the file at `path`, answering the bytes
  // written.
  pub fn write_file_str(path: &Path, contents: str) -> Result<usize, OsError> {
    _ := path
    _ := contents
    panic("file io is not implemented for this target yet")
  }

  // Writes `data` to the file at `path`, answering the bytes written.
  pub fn write_file_bytes(path: &Path, data: &[u8]) -> Result<usize, OsError> {
    _ := path
    _ := data
    panic("file io is not implemented for this target yet")
  }
}

// Why a file did not arrive as a string: the read failed, or the
// bytes it held are not well-formed UTF-8.
pub enum ReadStrError {
  Io(OsError),
  InvalidUtf8(Utf8Error),
}

// The whole file at `path` as a string, or the reason it did not
// arrive as one.
pub fn read_file_str(path: &Path) -> Result<String, ReadStrError> {
  match read_file_bytes(path) {
    Result::Ok(bytes) => {
      match String::try_from_slice(bytes.as_slice()) {
        Result::Ok(text) => {
          ret Result::Ok(text)
        }
        Result::Err(e) => {
          ret Result::Err(ReadStrError::InvalidUtf8(e))
        }
      }
    }
    Result::Err(e) => {
      ret Result::Err(ReadStrError::Io(e))
    }
  }
}
