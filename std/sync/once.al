// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// `alcy/std/sync`: one-shot initialization.
//
// The once runs its initializer at most once across the process. It is
// a flag under a mutex rather than pthread_once: the call wants no
// context pointer, and a function the caller passes carries one
// naturally if it is captured already. A thread blocked in `call_once`
// while another runs the initializer waits for the winner.

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use package::mutex::Mutex

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub struct Once {
  done: Mutex<bool>,
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
impl Once {
  pub fn new() -> Once {
    ret Once { done: Mutex::<bool>::new(false) }
  }

  // Runs `f` once, on the first call. Later calls return without
  // running it again, even if the first run panicked — a panic here
  // is aborting the process, so no other thread can observe the
  // half-finished state.
  pub fn call_once(self: &Self, f: () -> ()) {
    mut guard := self.done.lock()
    if *guard.get() {
      ret
    }
    f()
    *guard.get_mut() = true
  }

  // Whether the initializer has run.
  pub fn is_completed(self: &Self) -> bool {
    guard := self.done.lock()
    ret *guard.get()
  }
}

#[when(testing && !target.freestanding && (target.os == "linux" || target.os == "darwin"))] {
  #[test]
  fn call_once_runs_the_initializer_exactly_once() {
    once := Once::new()
    count := Mutex::<i32>::new(0i32)
    once
      .call_once(
        [&count]() ->
          {
            mut guard := count.lock()
            current := *guard.get()
            *guard.get_mut() = current + 1i32
          }
      )
    once
      .call_once(
        [&count]() ->
          {
            mut guard := count.lock()
            current := *guard.get()
            *guard.get_mut() = current + 1i32
          }
      )
    guard := count.lock()
    assert(*guard.get() == 1i32, "the initializer ran exactly once")
  }

  #[test]
  fn a_fresh_once_is_not_completed() {
    once := Once::new()
    assert(!once.is_completed(), "no call has run yet")
    once.call_once(() -> {})
    assert(once.is_completed(), "the first call marks it complete")
  }

  fn assert(ok: bool, what: str) {
    if !ok {
      panic(what)
    }
  }
}
