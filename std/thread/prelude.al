// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Toolchain standard library, `alcy/std` project, `thread` package.
//
// This file is the package's facade: the re-exports below are the
// package's implicit surface. The modules beside this one hold the
// definitions and are reachable by path.

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub use package::thread::spawn

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub use package::thread::JoinHandle

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub use package::thread::ThreadId

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub use package::thread::current

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub use package::thread::yield_now

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub use package::thread::sleep
