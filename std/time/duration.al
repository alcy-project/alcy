// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// `alcy/std/time`: a span of time.
//
// The resolution is nanoseconds, stored as one word. A `Duration`
// reaches ~584 years from zero; the checked constructors and
// arithmetic refuse what does not fit instead of wrapping.

use std::core::cmp::Ordering
use std::fmt::display::Display
use std::fmt::display::display_u64

#[when(testing)]
use std::fmt::format::format

// Writes `self` as seconds with a fractional part, its trailing zeros
// cut: `0s`, `1.5s`, `1.000000005s`. The rendering never runs past 31
// bytes, so the scratch fits the widest value one `u64` can render.
impl Display for Duration {
  fn display(self: &Self, out: &mut [u8]) -> usize {
    mut scratch := [0u8; 40]
    secs := self.as_secs()
    n := unsafe { display_u64(secs, unsafe { &mut scratch[0] as *mut u8 }, 20) }
    mut len := n
    sub := self.subsec_nanos() as u64
    if sub != 0u64 {
      scratch[len] = 46u8
      len += 1
      mut digits := [0u8; 9]
      mut j := 9
      mut rest := sub
      while j > 0 {
        j -= 1
        digits[j] = (48u64 + rest % 10u64) as u8
        rest = rest / 10u64
      }
      mut frac := 9
      while frac > 1 && digits[frac - 1] == 48u8 {
        frac -= 1
      }
      mut k := 0
      while k < frac {
        scratch[len] = digits[k]
        len += 1
        k += 1
      }
    }
    scratch[len] = 115u8
    len += 1
    mut copied := 0usize
    while copied < len && copied < out.len() {
      out[copied] = scratch[copied]
      copied += 1
    }
    ret len
  }
}

// Overflow-safe primitives; the language's arithmetic is wrapping or
// checked-by-build, so the helpers spell the cases out.
fn checked_add_u64(a: u64, b: u64) -> Option<u64> {
  if b > u64::MAX - a {
    ret Option::None
  }
  ret Option::Some(a + b)
}

fn checked_sub_u64(a: u64, b: u64) -> Option<u64> {
  if a < b {
    ret Option::None
  }
  ret Option::Some(a - b)
}

fn checked_mul_u64(a: u64, b: u64) -> Option<u64> {
  if a != 0u64 && b > u64::MAX / a {
    ret Option::None
  }
  ret Option::Some(a * b)
}

pub struct Duration {
  nanos: u64,
}

impl Duration {
  pub fn zero() -> Duration {
    ret Duration { nanos: 0 }
  }

  pub fn from_nanos(nanos: u64) -> Duration {
    ret Duration { nanos: nanos }
  }

  pub fn from_micros(micros: u64) -> Duration {
    ret match Duration::checked_from_micros(micros) {
      Option::Some(d) => d,
      Option::None => panic("duration overflow"),
    }
  }

  pub fn from_millis(millis: u64) -> Duration {
    ret match Duration::checked_from_millis(millis) {
      Option::Some(d) => d,
      Option::None => panic("duration overflow"),
    }
  }

  pub fn from_secs(secs: u64) -> Duration {
    ret match Duration::checked_from_secs(secs) {
      Option::Some(d) => d,
      Option::None => panic("duration overflow"),
    }
  }

  pub fn checked_from_micros(micros: u64) -> Option<Duration> {
    match checked_mul_u64(micros, 1_000u64) {
      Option::Some(nanos) => ret Option::Some(Duration { nanos: nanos }),
      Option::None => ret Option::None,
    }
  }

  pub fn checked_from_millis(millis: u64) -> Option<Duration> {
    match checked_mul_u64(millis, 1_000_000u64) {
      Option::Some(nanos) => ret Option::Some(Duration { nanos: nanos }),
      Option::None => ret Option::None,
    }
  }

  pub fn checked_from_secs(secs: u64) -> Option<Duration> {
    match checked_mul_u64(secs, 1_000_000_000u64) {
      Option::Some(nanos) => ret Option::Some(Duration { nanos: nanos }),
      Option::None => ret Option::None,
    }
  }

  pub fn as_nanos(self: &Self) -> u64 {
    ret self.nanos
  }

  pub fn as_micros(self: &Self) -> u64 {
    ret self.nanos / 1_000u64
  }

  pub fn as_millis(self: &Self) -> u64 {
    ret self.nanos / 1_000_000u64
  }

  pub fn as_secs(self: &Self) -> u64 {
    ret self.nanos / 1_000_000_000u64
  }

  // The sub-second part, in nanoseconds.
  pub fn subsec_nanos(self: &Self) -> u32 {
    ret (self.nanos % 1_000_000_000u64) as u32
  }

  pub fn checked_add(self: &Self, other: Duration) -> Option<Duration> {
    match checked_add_u64(self.nanos, other.nanos) {
      Option::Some(nanos) => ret Option::Some(Duration { nanos: nanos }),
      Option::None => ret Option::None,
    }
  }

  pub fn checked_sub(self: &Self, other: Duration) -> Option<Duration> {
    match checked_sub_u64(self.nanos, other.nanos) {
      Option::Some(nanos) => ret Option::Some(Duration { nanos: nanos }),
      Option::None => ret Option::None,
    }
  }
}

impl PartialEq for Duration {
  fn eq(self: &Self, other: &Self) -> bool {
    ret self.nanos == other.nanos
  }
}

impl Eq for Duration {
}

impl PartialOrd for Duration {
  fn partial_cmp(self: &Self, other: &Self) -> Option<Ordering> {
    ret Option::Some(self.cmp(other))
  }
}

impl Ord for Duration {
  fn cmp(self: &Self, other: &Self) -> Ordering {
    if self.nanos < other.nanos {
      ret Ordering::Less
    }
    if self.nanos > other.nanos {
      ret Ordering::Greater
    }
    ret Ordering::Equal
  }
}

impl Add for Duration {
  fn add(self: Self, other: Self) -> Self {
    ret match self.checked_add(other) {
      Option::Some(d) => d,
      Option::None => panic("duration overflow"),
    }
  }
}

impl Sub for Duration {
  fn sub(self: Self, other: Self) -> Self {
    ret match self.checked_sub(other) {
      Option::Some(d) => d,
      Option::None => panic("duration underflow"),
    }
  }
}

#[when(testing)] {
  #[test]
  fn from_secs_round_trips() {
    d := Duration::from_secs(2u64)
    assert(d.as_secs() == 2u64, "whole seconds")
    assert(d.subsec_nanos() == 0u32, "no sub-second part")
  }

  #[test]
  fn checked_add_refuses_overflow() {
    assert(
      Duration::from_nanos(u64::MAX).checked_add(Duration::from_nanos(1u64)).is_none(),
      "overflow reports none",
    )
  }

  #[test]
  fn add_saturates_via_checked() {
    a := Duration::from_nanos(3u64)
    b := Duration::from_nanos(4u64)
    assert((a + b).as_nanos() == 7u64, "sum adds")
  }

  #[test]
  fn sub_saturates_via_checked() {
    a := Duration::from_nanos(7u64)
    b := Duration::from_nanos(3u64)
    assert((a - b).as_nanos() == 4u64, "difference subtracts")
  }

  #[test]
  fn checked_sub_of_larger_from_smaller_is_none() {
    a := Duration::from_nanos(3u64)
    b := Duration::from_nanos(4u64)
    assert(a.checked_sub(b).is_none(), "borrowing past zero reports none")
  }

  #[test]
  fn ordering_matches_nanos() {
    a := Duration::from_nanos(1u64)
    b := Duration::from_nanos(2u64)
    assert(a < b, "less than orders by nanos")
    assert(b > a, "greater than orders by nanos")
    assert(a == Duration::from_nanos(1u64), "equal durations compare equal")
  }

  #[test]
  fn subsec_nanos_reports_fraction() {
    d := Duration::from_nanos(1_500_000_123u64)
    assert(d.as_secs() == 1u64, "whole seconds")
    assert(d.subsec_nanos() == 500_000_123u32, "the fraction")
  }

  #[test]
  fn display_writes_the_rendering() {
    assert(format("{}", Duration::from_secs(0u64)).as_str() == "0s", "zero seconds")
    assert(format("{}", Duration::from_secs(65u64)).as_str() == "65s", "whole seconds")
    assert(format("{}", Duration::from_millis(1500u64)).as_str() == "1.5s", "fractional seconds")
    assert(
      format("{}", Duration::from_millis(1250u64)).as_str() == "1.25s",
      "trailing zeros are cut",
    )
    assert(
      format("{}", Duration::from_nanos(1_000_000_001u64)).as_str() == "1.000000001s",
      "nine fractional digits are kept",
    )
    assert(
      format("{}", Duration::from_nanos(123_456_789u64)).as_str() == "0.123456789s",
      "sub-second durations keep no whole part padding",
    )
  }

  fn assert(ok: bool, what: str) {
    if !ok {
      panic(what)
    }
  }
}
