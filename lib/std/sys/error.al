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
// runtime answers a stable kind code for the number it reported, so
// the table is the target's own.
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

// The runtime maps the target's errno number to a stable kind code:
//   0 = Other, 1 = Interrupted, 2 = WouldBlock, 3 = NotFound,
//   4 = PermissionDenied, 5 = BrokenPipe, 6 = InvalidInput.
// The compiler provides it per target, so the table is the target's
// own.
intrinsic fn error_kind(code: i32) -> i32

// The kind of a raw error number.
fn kind_of(code: i32) -> ErrorKind {
  k := error_kind(code)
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
