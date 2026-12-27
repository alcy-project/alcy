// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// `alcy/std/time`: a monotonic clock for deadlines and intervals.
//
// The clock never moves backwards, so an `Instant` taken before an
// event is always safe to subtract from one taken after it. Reading
// the clock goes through libc's `clock_gettime`, which is why the
// module exists only on the Unix targets the C runtime serves, and
// not under the kernel-only link, which has no libc to call.

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use std::core::cmp::Ordering

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use package::duration::Duration

// Overflow-safe primitives; the language's arithmetic is wrapping or
// checked-by-build, so the helpers spell the cases out.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
fn u64_as_i64(v: u64) -> Option<i64> {
  if v > 9223372036854775807u64 {
    ret Option::None
  }
  ret Option::Some(v as i64)
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
fn checked_add_i64(a: i64, b: i64) -> Option<i64> {
  if b >= 0i64 {
    if a > 9223372036854775807i64 - b {
      ret Option::None
    }
    ret Option::Some(a + b)
  }
  if a < -9223372036854775807i64 - 1i64 - b {
    ret Option::None
  }
  ret Option::Some(a + b)
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
fn checked_sub_i64(a: i64, b: i64) -> Option<i64> {
  if b >= 0i64 {
    if a < -9223372036854775807i64 - 1i64 + b {
      ret Option::None
    }
    ret Option::Some(a - b)
  }
  if a > 9223372036854775807i64 + b {
    ret Option::None
  }
  ret Option::Some(a - b)
}

#[when(!target.freestanding && target.os == "linux")]
const CLOCK_MONOTONIC: i32 := 1

#[when(!target.freestanding && target.os == "darwin")]
const CLOCK_MONOTONIC: i32 := 6

#[repr(C)]
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
struct Timespec {
  sec: i64,
  nsec: i64,
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
extern "C" {
  fn clock_gettime(clk_id: i32, tp: *mut Timespec) -> i32
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub struct Instant {
  nanos: i64,
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
impl Instant {
  // The current reading of the monotonic clock.
  pub fn now() -> Instant {
    mut ts := Timespec { sec: 0i64, nsec: 0i64 }
    r := unsafe { clock_gettime(CLOCK_MONOTONIC, &mut ts as *mut Timespec) }
    if r != 0 {
      panic("clock_gettime failed")
    }
    ret Instant { nanos: ts.sec * 1_000_000_000i64 + ts.nsec }
  }

  // The span between two readings, or a panic when `earlier` was taken
  // after `self`. Use `checked_duration_since` where an inverted pair
  // is expected.
  pub fn duration_since(self: Self, earlier: Instant) -> Duration {
    match checked_sub_i64(self.nanos, earlier.nanos) {
      Option::Some(diff) => {
        if diff < 0i64 {
          panic("an instant precedes its earlier reading")
        }
        ret Duration::from_nanos(diff as u64)
      }
      Option::None => panic("duration overflow"),
    }
  }

  // The span when `earlier` is not before `self`, `None` otherwise.
  pub fn checked_duration_since(self: Self, earlier: Instant) -> Option<Duration> {
    match checked_sub_i64(self.nanos, earlier.nanos) {
      Option::Some(diff) => {
        if diff < 0i64 {
          ret Option::None
        }
        ret Option::Some(Duration::from_nanos(diff as u64))
      }
      Option::None => ret Option::None,
    }
  }

  // `self - earlier`, clamped at zero when the earlier reading is
  // ahead. The clock cannot move backwards, but a clamp keeps the
  // subtraction meaning what it says even so.
  pub fn saturating_duration_since(self: Self, earlier: Instant) -> Duration {
    match checked_sub_i64(self.nanos, earlier.nanos) {
      Option::Some(diff) => {
        if diff < 0i64 {
          ret Duration::zero()
        }
        ret Duration::from_nanos(diff as u64)
      }
      Option::None => ret Duration::zero(),
    }
  }

  pub fn elapsed(self: Self) -> Duration {
    ret Instant::now().saturating_duration_since(self)
  }

  pub fn checked_add_duration(self: Self, d: Duration) -> Option<Instant> {
    match u64_as_i64(d.as_nanos()) {
      Option::Some(dn) => {
        match checked_add_i64(self.nanos, dn) {
          Option::Some(nanos) => ret Option::Some(Instant { nanos: nanos }),
          Option::None => ret Option::None,
        }
      }
      Option::None => ret Option::None,
    }
  }

  pub fn add_duration(self: Self, d: Duration) -> Instant {
    match self.checked_add_duration(d) {
      Option::Some(t) => ret t,
      Option::None => panic("instant overflow"),
    }
  }

  pub fn checked_sub_duration(self: Self, d: Duration) -> Option<Instant> {
    match u64_as_i64(d.as_nanos()) {
      Option::Some(dn) => {
        match checked_sub_i64(self.nanos, dn) {
          Option::Some(nanos) => ret Option::Some(Instant { nanos: nanos }),
          Option::None => ret Option::None,
        }
      }
      Option::None => ret Option::None,
    }
  }
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
impl PartialEq for Instant {
  fn eq(self: &Self, other: &Self) -> bool {
    ret self.nanos == other.nanos
  }
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
impl Eq for Instant {
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
impl PartialOrd for Instant {
  fn partial_cmp(self: &Self, other: &Self) -> Option<Ordering> {
    ret Option::Some(self.cmp(other))
  }
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
impl Ord for Instant {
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

#[when(testing && !target.freestanding && (target.os == "linux" || target.os == "darwin"))] {
  #[test]
  fn now_is_monotone() {
    a := Instant::now()
    b := Instant::now()
    assert(a <= b, "a later read is not before an earlier one")
  }

  #[test]
  fn duration_since_measures_forward() {
    a := Instant::now()
    b := a.add_duration(Duration::from_nanos(1_000_000u64))
    d := b.duration_since(a)
    assert(d.as_nanos() == 1_000_000u64, "the reading advanced by the added span")
  }

  #[test]
  fn duration_since_rejects_an_inversion() {
    a := Instant::now()
    b := a.add_duration(Duration::from_nanos(1u64))
    assert(b.checked_duration_since(a).is_some(), "forward difference exists")
    assert(a.checked_duration_since(b).is_none(), "backward difference is none")
  }

  #[test]
  fn add_duration_overflow_reports_none() {
    a := Instant { nanos: i64::MAX }
    assert(a.checked_add_duration(Duration::from_nanos(1u64)).is_none(), "overflow reports none")
  }

  #[test]
  fn elapsed_is_not_negative() {
    a := Instant::now()
    d := a.elapsed()
    assert(d.as_nanos() >= 0u64, "elapsed never underflows")
  }

  fn assert(ok: bool, what: str) {
    if !ok {
      panic(what)
    }
  }
}
