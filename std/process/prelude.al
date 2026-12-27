// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Toolchain standard library, `alcy/std` project, `process` package.
//
// This file is the package's facade: the re-exports below are the
// package's implicit surface. The modules beside this one hold the
// definitions and are reachable by path.

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub use package::process::Child

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub use package::process::Command

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub use package::process::ExitStatus

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub use package::process::Output

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub use package::process::Stdio
