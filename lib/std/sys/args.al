// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// `alcy/std/sys`: the process's arguments.
//
// The runtime keeps the argument vector and answers two accessors:
// how many entries there are, and where one starts. The parts the
// runtime used to scan for - the byte length of an entry - happen
// here, over the bytes the kernel handed the process.

use package::raw::cstr_len

extern "C" {
  // The number of arguments, the program name first.
  fn alcy_arg_count() -> i64

  // The bytes of argument `index`, unterminated in the count and
  // terminated in fact. Null when the index is past the end.
  fn alcy_arg_ptr(index: i64) -> *u8
}

// The number of arguments, the program name first.
pub unsafe fn arg_count() -> i64 {
  ret unsafe { alcy_arg_count() }
}

// Argument `i` as a view of raw bytes, or an empty view when `i` is
// out of range. The bytes belong to the process.
pub unsafe fn arg(i: i64) -> &[u8] {
  ptr := unsafe { alcy_arg_ptr(i) }
  if ptr as usize == 0 {
    panic("argument index out of range")
  }
  n := unsafe { cstr_len(ptr) }
  ret unsafe { slice_from_parts(&*ptr, n) }
}
