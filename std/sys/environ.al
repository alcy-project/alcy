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
// intrinsics instead, so nothing there calls the accessor.

// The bytes of environment entry `index`, a `NAME=VALUE` pair NUL-
// terminated in fact; null past the end of the table. The bytes belong
// to the process, which is why the accessor is unsafe.
pub unsafe intrinsic fn environ_entry(index: i64) -> *u8
