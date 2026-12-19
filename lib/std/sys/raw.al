// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// `alcy/std/sys`: the faithful descriptor calls.

use core::mem::read as intrinsic_read
use package::error::from_errno

// One `write(2)`, answering the byte count or the negated error
// number the call reported. The compiler provides it per target
intrinsic fn sys_write(fd: i32, buf: str) -> i64

// One `read(2)`, the same way. The caller guarantees room for
// `out_len` bytes at `out`, which is why the declaration carries
// `unsafe`.
unsafe intrinsic fn sys_read(fd: i32, out: &mut u8, out_len: usize) -> i64

fn write_text(fd: Fd, text: str) -> Result<usize, OsError> {
  n := sys_write(fd.raw(), text)
  if n < 0 {
    ret Result::Err(from_errno((0 - n) as u32).or_panic("a reported errno is never zero"))
  }
  ret Result::Ok(n as usize)
}

// One `write(2)`: the bytes it accepted, or the error it reported. A
// short write is the caller's to see; nothing is retried here, and
// the print path retries in its own loop.
pub fn write(fd: Fd, bytes: &[u8]) -> Result<usize, OsError> {
  if bytes.len() == 0 {
    ret Result::Ok(0)
  }
  // The call underneath consumes a pointer and a length and never
  // reads the bytes as text; the view only has to name them.
  view := unsafe { str_from_parts(slice_at(bytes, 0), bytes.len()) }
  ret write_text(fd, view)
}

// The text form of `write`: the string's bytes, uninterpreted either
// way.
pub fn write_str(fd: Fd, text: str) -> Result<usize, OsError> {
  ret write_text(fd, text)
}

// One `read(2)`: the bytes it filled, zero at the end of input, or
// the error it reported. A short read is the caller's to see.
pub fn read(fd: Fd, out: &mut [u8]) -> Result<usize, OsError> {
  n_out := out.len()
  if n_out == 0 {
    ret Result::Ok(0)
  }
  n := unsafe { sys_read(fd.raw(), slice_at_mut(out, 0), n_out) }
  if n < 0 {
    ret Result::Err(from_errno((0 - n) as u32).or_panic("a reported errno is never zero"))
  }
  ret Result::Ok(n as usize)
}

#[when(testing)] {
  #[test]
  fn closed_descriptor_write_reports_error() {
    written := write_str(unsafe { Fd::from_raw(-1) }, "x")
    assert(written.is_err(), "the call reports the error the system answered")
  }

  fn assert(ok: bool, what: str) {
    if !ok {
      panic(what)
    }
  }
}

// The byte length of a NUL-terminated string, counted from `ptr`.
// Nothing about the buffer is known but the terminator; the bytes are
// read one at a time because the length is what the kernel did not
// tell us.
pub unsafe fn cstr_len(ptr: *u8) -> usize {
  mut n := 0usize
  loop {
    b := unsafe { intrinsic_read(ptr_offset(ptr, n as isize)) }
    if b == 0u8 {
      ret n
    }
    n = n + 1
  }
}
