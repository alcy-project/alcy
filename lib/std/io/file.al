// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// `alcy/std/io`: reading and writing whole files. The path is the
// platform's own spelling, and the path is not interpreted.

use path::prelude::Path
use sys::error::from_errno

// The byte count of the file at `path`, or the negated error number
// when it cannot be opened. The path is NUL-terminated in a temporary
// slot.
unsafe intrinsic fn file_size(path: &[u8]) -> i64

// Reads up to `out_len` bytes from the file at `path` into the bytes
// `out` names, answering the bytes read or the negated error number
// when it cannot be opened. The caller must have room for `out_len`
// bytes at `out`.
unsafe intrinsic fn read_file_into(path: &[u8], out: &mut u8, out_len: usize) -> i64

// Writes `data` to the file at `path`, answering the bytes written
// or the negated error number when it cannot be opened. The path is
// NUL-terminated in a temporary slot and an existing file is
// truncated.
unsafe intrinsic fn write_file_all(path: &[u8], data: str) -> i64

// The byte form of `write_file_all`: `data` is a byte view instead of
// a string, so a file need not hold well-formed text.
unsafe intrinsic fn write_file_all_bytes(path: &[u8], data: &[u8]) -> i64

// The whole file at `path` as bytes, or the error that kept it from
// being read.
pub fn read_file_bytes(path: &Path) -> Result<Vec<u8>, OsError> {
  bytes := path.encoded_bytes()
  n := unsafe { file_size(bytes.as_slice()) }
  if n < 0 {
    ret Result::Err(from_errno((-n) as u32).or_panic("a reported errno is never zero"))
  }
  mut buf := Vec::<u8>::with_capacity(n as usize)
  {
    spare := unsafe { buf.spare_capacity_mut() }
    len := spare.len()
    mut m := 0i64
    if len > 0 {
      m = unsafe {
        read_file_into(bytes.as_slice(), &mut *(slice_at_mut(spare, 0) as *mut u8), len)
      }
    }
    if m < 0 {
      ret Result::Err(from_errno((-m) as u32).or_panic("a reported errno is never zero"))
    }
    unsafe { buf.set_len(m as usize) }
  }
  ret Result::Ok(buf)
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

// Writes `contents` to the file at `path`, answering the bytes
// written. An existing file is truncated.
pub fn write_file_str(path: &Path, contents: str) -> Result<usize, OsError> {
  bytes := path.encoded_bytes()
  n := unsafe { write_file_all(bytes.as_slice(), contents) }
  if n < 0 {
    ret Result::Err(from_errno((-n) as u32).or_panic("a reported errno is never zero"))
  }
  ret Result::Ok(n as usize)
}

// Writes `data` to the file at `path`, answering the bytes written.
// An existing file is truncated, and the bytes need not be well-formed
// text.
pub fn write_file_bytes(path: &Path, data: &[u8]) -> Result<usize, OsError> {
  bytes := path.encoded_bytes()
  n := unsafe { write_file_all_bytes(bytes.as_slice(), data) }
  if n < 0 {
    ret Result::Err(from_errno((-n) as u32).or_panic("a reported errno is never zero"))
  }
  ret Result::Ok(n as usize)
}
