// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// `alcy/std/sync`: one waits, another nudges.
//
// The condition variable is a `pthread_cond_t` behind a pointer, moved
// freely like a `Mutex`. A wait atomically releases the mutex and
// sleeps; the wakeup re-acquires it, so the guard a wait returns
// protects the predicate the waiter re-checks. Spurious wakeups are
// permitted by the C library, so the waiter loops on its predicate.

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
extern "C" {
  fn pthread_cond_init(cond: *mut u64, attr: *u8) -> i32

  fn pthread_cond_destroy(cond: *mut u64) -> i32

  fn pthread_cond_wait(cond: *mut u64, mutex: *mut u64) -> i32

  fn pthread_cond_timedwait(cond: *mut u64, mutex: *mut u64, abstime: *mut Timespec) -> i32

  fn pthread_cond_signal(cond: *mut u64) -> i32

  fn pthread_cond_broadcast(cond: *mut u64) -> i32

  fn clock_gettime(clk_id: i32, tp: *mut Timespec) -> i32
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use std::alloc::heap::alloc

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use std::alloc::heap::dealloc

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use package::mutex::MutexGuard

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use std::time::duration::Duration

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
#[repr(C)]
struct Timespec {
  sec: i64,
  nsec: i64,
}

// EINTR on both Linux and macOS; a signal landing in the wait is a
// spurious wakeup, not a failure.
#[when(!target.freestanding && target.os == "linux")]
const EINTR: i32 := 4

#[when(!target.freestanding && target.os == "darwin")]
const EINTR: i32 := 4

#[when(!target.freestanding && target.os == "linux")]
const ETIMEDOUT: i32 := 110

#[when(!target.freestanding && target.os == "darwin")]
const ETIMEDOUT: i32 := 60

// CLOCK_REALTIME, which pthread_cond_timedwait measures against, is 0
// on both Linux and macOS.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
const CLOCK_REALTIME: i32 := 0

// glibc 48, musl 48, macOS 40 bytes; the buffer stays 64 bytes.
// Growing it is a compatibility fix, not an optimization.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub struct Condvar {
  storage: *mut MaybeUninit<[u64; 8]>,
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
impl Condvar {
  pub fn new() -> Condvar {
    block := unsafe { alloc::<[u64; 8]>(1) }
    init := unsafe { pthread_cond_init((&mut *block) as *mut u64, 0 as *u8) }
    if init != 0 {
      unsafe { dealloc(block, 1) }
      panic("pthread_cond_init failed")
    }
    ret Condvar { storage: (&mut *block) as *mut MaybeUninit<[u64; 8]> }
  }

  fn sys(self: &Self) -> *mut u64 {
    ret self.storage as *mut u64
  }

  // Waits for a notification, releasing the mutex for the waiter and
  // re-acquiring it before returning. Spurious wakeups, including a
  // signal landing in the wait, are possible; check the predicate
  // after every return.
  pub fn wait<T>(self: &Self, guard: MutexGuard<T>) -> MutexGuard<T> {
    loop {
      rc := unsafe { pthread_cond_wait(self.sys(), guard.storage) }
      if rc == 0 {
        ret guard
      }
      if rc == EINTR {
        continue
      }
      panic("pthread_cond_wait failed")
    }
  }

  // Like `wait`, but gives up after `dur` and reports it. The clock is
  // the wall clock, as pthread_cond_timedwait measures.
  pub fn wait_timeout<T>(self: &Self, guard: MutexGuard<T>, dur: Duration) -> (MutexGuard<T>, bool) {
    mut ts := Timespec { sec: 0i64, nsec: 0i64 }
    rc := unsafe { clock_gettime(CLOCK_REALTIME, &mut ts as *mut Timespec) }
    if rc != 0 {
      panic("clock_gettime failed")
    }
    mut secs := dur.as_secs()
    if secs > 9223372036854775807u64 {
      secs = 9223372036854775807u64
    }
    nsec := ts.nsec + (dur.subsec_nanos() as i64)
    target :=
      Timespec {
        sec: ts.sec + (secs as i64) + nsec / 1_000_000_000i64,
        nsec: nsec % 1_000_000_000i64,
      }
    loop {
      mut deadline := target
      rc := unsafe {
        pthread_cond_timedwait(self.sys(), guard.storage, &mut deadline as *mut Timespec)
      }
      if rc == 0 {
        ret (guard, false)
      }
      if rc == ETIMEDOUT {
        ret (guard, true)
      }
      if rc == EINTR {
        continue
      }
      panic("pthread_cond_timedwait failed")
    }
  }

  // Wakes one waiter, if any.
  pub fn notify_one(self: &Self) {
    _ := unsafe { pthread_cond_signal(self.sys()) }
  }

  // Wakes all waiters, if any.
  pub fn notify_all(self: &Self) {
    _ := unsafe { pthread_cond_broadcast(self.sys()) }
  }

  fn drop(self: Self) {
    _ := unsafe { pthread_cond_destroy(self.sys()) }
    unsafe { dealloc(&mut *self.storage, 1) }
  }
}

#[when(testing && !target.freestanding && (target.os == "linux" || target.os == "darwin"))] {
  #[test]
  fn wait_timeout_elapses_without_a_notifier() {
    m := Mutex::<i32>::new(0i32)
    cv := Condvar::new()
    guard := m.lock()
    out := cv.wait_timeout(guard, Duration::from_millis(50u64))
    assert(out.1, "a wait with no notifier reports the timeout")
    assert(*out.0.get() == 0i32, "the value is untouched")
  }

  fn assert(ok: bool, what: str) {
    if !ok {
      panic(what)
    }
  }
}
