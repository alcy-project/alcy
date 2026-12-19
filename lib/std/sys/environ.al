// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// `alcy/std/sys`: the environment the process inherited.
//
// The runtime keeps the table the platform handed over and answers
// one accessor: where the index-th entry starts, or null past the
// end. An entry is `NAME=VALUE` as raw bytes, NUL-terminated, and
// the table ends in a null entry; the scan over both lives in the
// `env` package. Windows answers its own lookup from its wide block
// and reaches the package through the `environ_exists`/`environ_value`
// intrinsics instead, so no accessor is declared there.

#[when(target.os != "windows")]
extern "C" {
  // The bytes of environment entry `index`; null past the end.
  fn alcy_environ_entry(index: i64) -> *u8
}

#[when(target.os != "windows")]
// The `index`-th entry's bytes, or null past the end of the table.
pub unsafe fn environ_entry(index: i64) -> *u8 {
  ret unsafe { alcy_environ_entry(index) }
}
