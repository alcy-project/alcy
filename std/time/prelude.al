// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Toolchain standard library, `alcy/std` project, `time` package.
//
// This file is the package's facade: the re-exports below are the
// package's implicit surface. The modules beside this one hold the
// definitions and are reachable by path.

pub use package::duration::Duration

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub use package::instant::Instant
