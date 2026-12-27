// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// `alcy/std/sys`: the descriptor a call names.

// A descriptor the system knows. The nominal type keeps a descriptor
// from mixing with the counts and flags around it.
pub struct Fd {
  number: i32,
}

impl Fd {
  // The three descriptors the process starts with.
  pub fn stdin() -> Fd {
    ret Fd { number: 0 }
  }

  pub fn stdout() -> Fd {
    ret Fd { number: 1 }
  }

  pub fn stderr() -> Fd {
    ret Fd { number: 2 }
  }

  // The number the calls take, for a program that obtained a
  // descriptor outside this package.
  pub fn raw(self: &Self) -> i32 {
    ret self.number
  }

  // A descriptor from a number the system named. The caller
  // guarantees the system named it: an open descriptor, not a closed
  // or invented number.
  pub unsafe fn from_raw(number: i32) -> Fd {
    ret Fd { number: number }
  }

  // A descriptor from a number that could name one: `None` where the
  // number is negative, which no descriptor is.
  pub fn try_from_raw(number: i32) -> Option<Fd> {
    if number < 0 {
      ret Option::None
    }
    ret Option::Some(Fd { number: number })
  }
}

#[when(testing)] {
  #[test]
  fn stdin_names_descriptor_zero() {
    assert(Fd::stdin().raw() == 0, "the standard input is descriptor zero")
  }

  #[test]
  fn stdout_names_descriptor_one() {
    assert(Fd::stdout().raw() == 1, "the standard output is descriptor one")
  }

  #[test]
  fn stderr_names_descriptor_two() {
    assert(Fd::stderr().raw() == 2, "the standard error is descriptor two")
  }

  #[test]
  fn from_raw_keeps_given_number() {
    assert(unsafe { Fd::from_raw(7) }.raw() == 7, "a descriptor names the number it was built from")
  }

  #[test]
  fn from_raw_round_trips_descriptor_number() {
    assert(
      unsafe { Fd::from_raw(Fd::stdout().raw()) }.raw() == 1,
      "the number comes back out unchanged",
    )
  }

  #[test]
  fn try_from_raw_rejects_negative_number() {
    assert(Fd::try_from_raw(-1).is_none(), "no descriptor is numbered below zero")
  }

  #[test]
  fn try_from_raw_accepts_number() {
    assert(
      Fd::try_from_raw(7).or_panic("seven could name a descriptor").raw() == 7,
      "a non-negative number names a descriptor",
    )
  }

  fn assert(ok: bool, what: str) {
    if !ok {
      panic(what)
    }
  }
}
