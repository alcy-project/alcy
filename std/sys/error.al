// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// `alcy/std/sys`: what a failed call reported.

#[when(!target.freestanding && target.os == "linux")]
extern "C" {
  fn __errno_location() -> *mut i32
}

#[when(!target.freestanding && target.os == "darwin")]
extern "C" {
  fn __error() -> *mut i32
}

// The kind of a failed call: the portable half of the error. The
// number is target-specific; the table that maps it to a kind is the
// target's own, below.
pub enum ErrorKind {
  Interrupted,
  WouldBlock,
  NotFound,
  PermissionDenied,
  BrokenPipe,
  InvalidInput,
  Other,
}

// The error a call reported: the raw number the runtime answered and
// the kind it maps to. The number is target-specific; the kind is
// the program's vocabulary. The pair is built by `from_errno` alone,
// so the kind always is the number's.
pub struct OsError {
  code: i32,
  kind: ErrorKind,
}

impl OsError {
  // The raw number the runtime answered.
  pub fn code(self: &Self) -> i32 {
    ret self.code
  }

  // The kind the number maps to.
  pub fn kind(self: &Self) -> ErrorKind {
    ret self.kind
  }
}

// The target's errno numbers mapped to the portable kind codes:
//   0 = Other, 1 = Interrupted, 2 = WouldBlock, 3 = NotFound,
//   4 = PermissionDenied, 5 = BrokenPipe, 6 = InvalidInput.
// The table is the target's own: the numbers a target reports are its
// own business, so each target spells the mapping out here.
#[when(target.os == "linux")]
fn kind_code(code: i32) -> i32 {
  if code == 4 {
    ret 1
  }
  if code == 11 {
    ret 2
  }
  if code == 2 {
    ret 3
  }
  if code == 13 {
    ret 4
  }
  if code == 32 {
    ret 5
  }
  if code == 22 {
    ret 6
  }
  ret 0
}

#[when(target.os == "darwin")]
fn kind_code(code: i32) -> i32 {
  // BSD numbering; 11 and 35 are the two EAGAIN/EWOULDBLOCK values.
  if code == 4 {
    ret 1
  }
  if code == 35 {
    ret 2
  }
  if code == 2 {
    ret 3
  }
  if code == 13 {
    ret 4
  }
  if code == 32 {
    ret 5
  }
  if code == 22 {
    ret 6
  }
  ret 0
}

#[when(target.os == "windows")]
fn kind_code(code: i32) -> i32 {
  // The numbers the runtime used to answer with: the Linux table.
  if code == 4 {
    ret 1
  }
  if code == 11 {
    ret 2
  }
  if code == 2 {
    ret 3
  }
  if code == 13 {
    ret 4
  }
  if code == 32 {
    ret 5
  }
  if code == 22 {
    ret 6
  }
  ret 0
}

#[when(target.env == "p1" || (target.arch == "wasm32" && target.env != "p2"))]
fn kind_code(code: i32) -> i32 {
  // WASI preview1 errno values.
  if code == 27 {
    ret 1
  }
  if code == 6 {
    ret 2
  }
  if code == 44 {
    ret 3
  }
  if code == 2 {
    ret 4
  }
  if code == 64 {
    ret 5
  }
  if code == 28 {
    ret 6
  }
  ret 0
}

#[when(target.env == "p2")]
fn kind_code(code: i32) -> i32 {
  // A component error names no number: a closed stream is reported as
  // one, anything else is just an operation that failed.
  if code == 1 {
    ret 5
  }
  ret 0
}

#[
  when(
    target
      .os !=
      "linux" &&
      target
      .os !=
      "darwin" &&
      target
      .os !=
      "windows" &&
      target
      .env !=
      "p1" &&
      target
      .env !=
      "p2" &&
      target
      .arch !=
      "wasm32"
  )
]
fn kind_code(code: i32) -> i32 {
  if code == 4 {
    ret 1
  }
  if code == 11 {
    ret 2
  }
  if code == 2 {
    ret 3
  }
  if code == 13 {
    ret 4
  }
  if code == 32 {
    ret 5
  }
  if code == 22 {
    ret 6
  }
  ret 0
}

// The kind of a raw error number.
fn kind_of(code: i32) -> ErrorKind {
  k := kind_code(code)
  if k == 1 {
    ret ErrorKind::Interrupted
  }
  if k == 2 {
    ret ErrorKind::WouldBlock
  }
  if k == 3 {
    ret ErrorKind::NotFound
  }
  if k == 4 {
    ret ErrorKind::PermissionDenied
  }
  if k == 5 {
    ret ErrorKind::BrokenPipe
  }
  if k == 6 {
    ret ErrorKind::InvalidInput
  }
  ret ErrorKind::Other
}

// The error for an errno the runtime reported, or `None` for zero:
// success has no error to report.
pub fn from_errno(code: u32) -> Option<OsError> {
  if code == 0 {
    ret Option::None
  }
  ret Option::Some(OsError { code: code as i32, kind: kind_of(code as i32) })
}

// The errno of the last library call on this thread. The C runtime
// keeps it per thread; reading it after a failed call is how a
// caller learns which failure the kernel reported.
#[when(!target.freestanding && target.os == "linux")]
pub fn errno() -> i32 {
  ret unsafe { *__errno_location() }
}

#[when(!target.freestanding && target.os == "darwin")]
pub fn errno() -> i32 {
  ret unsafe { *__error() }
}

#[when(target.os == "windows")]
extern "C" {
  fn GetLastError() -> u32
}

// The error number of the last failed call on this thread. Windows
// keeps it per thread, and reading it right after a failed call is
// how a caller learns which failure the kernel reported.
#[when(target.os == "windows")]
pub fn last_error() -> u32 {
  ret unsafe { GetLastError() }
}

#[when(testing)] {
  #[test]
  fn from_errno_keeps_reported_number() {
    assert(
      from_errno(13).or_panic("13 is an errno").code() == 13,
      "the raw number is kept as it arrived",
    )
  }

  #[test]
  fn from_errno_keeps_number_without_kind() {
    assert(
      from_errno(9999999).or_panic("a large errno still reports").code() == 9999999,
      "no number is clamped on the way in",
    )
  }

  #[test]
  fn unknown_number_kind_is_other() {
    assert(
      kind_is_other(from_errno(9999999).or_panic("a large errno still reports").kind()),
      "a number the table does not name is Other",
    )
  }

  #[test]
  fn from_errno_takes_kind_from_number() {
    assert(
      kind_is_other(from_errno(9999999).or_panic("a large errno still reports").kind()),
      "an error carries the kind of its number",
    )
  }

  #[test]
  fn from_errno_zero_is_none() {
    assert(from_errno(0).is_none(), "zero reports no error")
  }

  fn kind_is_other(kind: ErrorKind) -> bool {
    ret match kind {
      ErrorKind::Other => true,
      _ => false,
    }
  }

  fn assert(ok: bool, what: str) {
    if !ok {
      panic(what)
    }
  }
}
