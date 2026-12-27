// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Toolchain standard library, `alcy/std` project, `arch` package.
//
// This file is the package's root module and its implicit surface.
//
// Target-specific operations: Linux system calls (`syscall`), caches,
// barriers, port I/O.
//
// The `syscall` module holds the Linux raw system call surface, per
// architecture, and is reached by path rather than re-exported here:
// `use std::arch::syscall::syscall3` and the `SYS_*` numbers beside it.
