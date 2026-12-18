// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// `alcy/std/thread`: spawning and waiting on threads.
//
// The thread is a pthread, created and joined through the C library,
// so this module exists only on the Unix targets the C runtime serves,
// and not under the kernel-only link, which has no libc to call. The
// handle a spawn returns owns its thread's join: consuming it by
// `join` waits and takes the value the closure evaluated to,
// `detach` lets the thread run to its end on its own. Dropping the
// handle detaches, like every ownership transfer that ends without a
// join. The result slot leaks when neither ever runs, the same
// outcome as a detached thread elsewhere.
//
// A closure that captures a borrow and runs on another thread is
// unsound wherever the borrow can dangle; nothing here can check
// that for you, so closures handed to `spawn` should capture by
// value.

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use alloc::heap::alloc
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use alloc::heap::dealloc
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use alloc::heap::uninit_assume
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use alloc::heap::uninit_write
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use core::mem::drop_in_place
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use core::mem::read
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use sys::error::OsError
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use sys::error::from_errno
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use time::duration::Duration
#[when(testing && !target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use alloc::vec::Vec

#[when(!target.freestanding && target.os == "linux")]
extern "C" {
  fn __errno_location() -> *mut i32
}

#[when(!target.freestanding && target.os == "darwin")]
extern "C" {
  fn __error() -> *mut i32
}

// pthread_create is the one creation entry point on both platforms;
// the attributes pointer stays null for the defaults. A pthread_t is
// an unsigned word on both 64-bit ABIs, so it rides as a u64.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
extern "C" {
  fn pthread_create(
    thread: *mut u64,
    attr: *u8,
    start: extern "C" fn(*mut u8) -> *mut u8,
    arg: *mut u8,
  ) -> i32
  fn pthread_join(thread: u64, retval: *mut *mut u8) -> i32
  fn pthread_detach(thread: u64) -> i32
  fn pthread_self() -> u64
  fn pthread_equal(a: u64, b: u64) -> i32
  fn sched_yield() -> i32
  fn nanosleep(req: *Timespec, rem: *mut Timespec) -> i32
}

#[when(!target.freestanding && target.os == "linux")]
fn errno() -> i32 {
  ret unsafe { *__errno_location() }
}

#[when(!target.freestanding && target.os == "darwin")]
fn errno() -> i32 {
  ret unsafe { *__error() }
}

// EINTR on both Linux and macOS; a signal landing in nanosleep does
// not mean the wait ended.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
const EINTR: i32 := 4

// `struct timespec` on the 64-bit Unix ABIs: two 64-bit words.
#[repr(C)]
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
struct Timespec {
  sec: i64,
  nsec: i64,
}

// What the thread runs and where the result goes: one allocation
// holds the closure, and the thread's entry is generic over both the
// closure type and the result, so each instantiation is a distinct
// `extern "C"` callable.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
struct SpawnState<R> {
  f: () -> R,
  slot: *mut MaybeUninit<R>,
}

// The pthread entry. Moves the closure out of the heap block, runs it,
// ends the captures, and leaves the result in the slot `spawn` handed
// over. The block is the closure's home; ending it here is what lets
// `spawn` allocate it once without knowing `F` at the join site.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
extern "C" fn spawn_trampoline<R>(arg: *mut u8) -> *mut u8 {
  state := unsafe { &mut *(arg as *mut SpawnState<R>) }
  result := (state.f)()
  unsafe { uninit_write(&mut *state.slot, result) }
  unsafe { drop_in_place(&mut state.f) }
  unsafe { dealloc(&mut *(arg as *mut MaybeUninit<SpawnState<R>>), 1) }
  ret 0 as *mut u8
}

// The handle a spawned thread runs behind. `R` is the closure's
// result; consuming the handle by `join` takes it back out.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub struct JoinHandle<R> {
  tid: u64,
  slot: *mut MaybeUninit<R>,
  joined: bool,
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
impl<R> JoinHandle<R> {
  // Waits for the thread and hands back its value. `Err` reports what
  // `pthread_join` reported. A thread that panicked already ended the
  // process with the panic, so reaching here means it returned a value.
  pub fn join(mut self: Self) -> Result<R, OsError> {
    rc := unsafe { pthread_join(self.tid, 0 as *mut *mut u8) }
    self.joined = true
    if rc != 0 {
      ret Result::Err(from_errno(rc as u32).or_panic("a reported pthread error is an errno"))
    }
    slot := self.slot
    self.slot = 0 as *mut MaybeUninit<R>
    value := unsafe { read(uninit_assume(&mut *slot) as *R) }
    unsafe { dealloc(&mut *slot, 1) }
    ret Result::Ok(value)
  }

  // Closes the handle without waiting for the thread. The thread
  // runs to its end; its result is discarded.
  pub fn detach(mut self: Self) {
    if !self.joined {
      _ := unsafe { pthread_detach(self.tid) }
      self.joined = true
      // The result slot cannot be freed here: the thread may still
      // be about to write it, and nothing will ever read it now.
    }
  }

  // Dropping the handle detaches the thread.
  fn drop(self: Self) {
    if !self.joined {
      _ := unsafe { pthread_detach(self.tid) }
    }
  }
}

// The calling thread's identity. Two ids compare equal when they name
// the same thread; copies of one id do too.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub struct ThreadId {
  id: u64,
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
impl ThreadId {
  pub fn as_raw(self: &Self) -> u64 {
    ret self.id
  }
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
impl PartialEq for ThreadId {
  fn eq(self: &Self, other: &Self) -> bool {
    ret unsafe { pthread_equal(self.id, other.id) } != 0
  }
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
impl Eq for ThreadId {
}

// Spawns `f` on a new thread. The closure must not borrow from the
// spawner's frame: nothing checks that, and the borrow would dangle
// on the thread. Capture by moving into the closure instead.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub fn spawn<R>(f: () -> R) -> Result<JoinHandle<R>, OsError> {
  slot := unsafe { alloc::<MaybeUninit<R>>(1) }
  slot_ptr := (&mut *slot) as *mut MaybeUninit<R>
  state := unsafe { alloc::<SpawnState<R>>(1) }
  uninit_write(&mut *state, SpawnState { f: f, slot: slot_ptr })
  mut tid := 0u64
  state_ptr := (&mut *state) as *mut MaybeUninit<SpawnState<R>>
  rc := unsafe {
    pthread_create(
      (&mut tid) as *mut u64,
      0 as *u8,
      spawn_trampoline::<R>,
      state_ptr as *mut u8,
    )
  }
  if rc != 0 {
    s := unsafe { uninit_assume(&mut *state) }
    unsafe { drop_in_place(&mut s.f) }
    unsafe { dealloc(&mut *state, 1) }
    unsafe { dealloc(&mut *slot, 1) }
    ret Result::Err(from_errno(rc as u32).or_panic("a reported pthread error is an errno"))
  }
  ret Result::Ok(JoinHandle { tid: tid, slot: slot_ptr, joined: false })
}

// The calling thread's identifier.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub fn current() -> ThreadId {
  ret ThreadId { id: unsafe { pthread_self() } }
}

// A hint to the scheduler that other threads may run.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub fn yield_now() {
  _ := unsafe { sched_yield() }
}

// Sleeps for `dur`, resuming after interruptions until the whole span
// has passed.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub fn sleep(dur: Duration) {
  mut secs := dur.as_secs()
  if secs > 9223372036854775807u64 {
    secs = 9223372036854775807u64
  }
  mut req := Timespec { sec: secs as i64, nsec: dur.subsec_nanos() as i64 }
  loop {
    mut rem := Timespec { sec: 0i64, nsec: 0i64 }
    rc := unsafe { nanosleep(&req as *Timespec, &mut rem as *mut Timespec) }
    if rc == 0 {
      ret
    }
    if errno() != EINTR {
      ret
    }
    req = rem
  }
}

#[when(testing && !target.freestanding && (target.os == "linux" || target.os == "darwin"))] {
  #[test]
  fn spawn_returns_the_closure_value() {
    handle := spawn(() -> 42i32).or_panic("the spawn should succeed")
    value := handle.join().or_panic("the thread should join")
    assert(value == 42i32, "the closure's value comes back across join")
  }

  #[test]
  fn a_moved_capture_reaches_the_thread() {
    mut items := Vec::<i32>::new()
    items.push(7i32)
    items.push(8i32)
    handle := spawn([items] () -> items.len()).or_panic("the spawn should succeed")
    len := handle.join().or_panic("the thread should join")
    assert(len == 2usize, "the capture moved into the thread")
  }

  #[test]
  fn current_is_the_calling_thread() {
    assert(current() == current(), "two reads in one thread compare equal")
  }

  #[test]
  fn yield_now_returns() {
    yield_now()
  }

  #[test]
  fn sleep_sleeps() {
    sleep(Duration::from_millis(1u64))
  }

  #[test]
  fn thread_ids_differ_across_threads() {
    parent := current()
    handle := spawn(() -> current()).or_panic("the spawn should succeed")
    child := handle.join().or_panic("the thread should join")
    assert(parent != child, "two threads report distinct ids")
  }

  fn assert(ok: bool, what: str) {
    if !ok {
      panic(what)
    }
  }
}
