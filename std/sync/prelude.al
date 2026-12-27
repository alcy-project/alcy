// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Toolchain standard library, `alcy/std` project, `sync` package.
//
// This file is the package's facade: the re-exports below are the
// package's implicit surface. The modules beside this one hold the
// definitions and are reachable by path.

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub use package::mutex::Mutex

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub use package::mutex::MutexGuard

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub use package::rwlock::RwLock

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub use package::rwlock::RwLockReadGuard

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub use package::rwlock::RwLockWriteGuard

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub use package::condvar::Condvar

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub use package::once::Once

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub use package::channel::channel

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub use package::channel::Sender

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub use package::channel::Receiver

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub use package::channel::SendError
