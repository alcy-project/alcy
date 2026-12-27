// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// `alcy/std/io`: the process arguments.

use std::sys::args::arg
use std::sys::args::arg_count

// The number of arguments, the program name first.
pub fn args_len() -> usize {
  count := unsafe { arg_count() }
  if count < 0 {
    ret 0
  }
  ret count as usize
}

// The argument at `i` as a vector of bytes, or `None` when the index
// is past the end. The program name is index zero. The bytes are
// copied out, so the result is this program's own.
pub fn arg_at(i: usize) -> Option<Vec<u8>> {
  if i >= args_len() {
    ret Option::None
  }
  bytes := unsafe { arg(i as i64) }
  ret Option::Some(Vec::<u8>::from_slice(bytes))
}

// The argument list by value, the program name first.
pub fn args() -> Vec<Vec<u8>> {
  n := args_len()
  mut out := Vec::<Vec<u8>>::with_capacity(n)
  mut i := 0 as usize
  while i < n {
    out.push(arg_at(i).or_panic("the count is the argument count"))
    i = i + 1
  }
  ret out
}

// Why an argument did not arrive as text: the index is past the
// end, or the bytes at it are not UTF-8 (and here they are, with the
// index they were found at).
pub enum ArgError {
  OutOfRange(usize),
  InvalidUtf8(usize, Vec<u8>),
}

// The same argument checked as text: every byte must spell scalars,
// or the refusal says which argument and why.
pub fn arg_at_str(i: usize) -> Result<String, ArgError> {
  match arg_at(i) {
    Option::Some(bytes) => {
      match String::try_from_slice(bytes.as_slice()) {
        Result::Ok(text) => {
          ret Result::Ok(text)
        }
        Result::Err(_) => {
          ret Result::Err(ArgError::InvalidUtf8(i, bytes))
        }
      }
    }
    Option::None => {
      ret Result::Err(ArgError::OutOfRange(i))
    }
  }
}

// The whole argument list checked as text, or the first argument
// that refused, with its index.
pub fn args_str() -> Result<Vec<String>, ArgError> {
  n := args_len()
  mut out := Vec::<String>::with_capacity(n)
  mut i := 0 as usize
  while i < n {
    match arg_at_str(i) {
      Result::Ok(text) => {
        out.push(text)
      }
      Result::Err(e) => {
        ret Result::Err(e)
      }
    }
    i = i + 1
  }
  ret Result::Ok(out)
}
