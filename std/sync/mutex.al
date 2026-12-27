// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// `alcy/std/sync`: one thread inside a critical section at a time.
//
// The mutex is a `pthread_mutex_t` behind a pointer, so a `Mutex`
// moves freely; the object the C library manipulates stays put. The
// guarded value lives inline. A lock's ownership is the guard: the
// guard unlocks when it drops, so a panic-free path never leaves the
// mutex held. There is no poisoning: panics abort, so a mutex that
// survives is never observed inconsistent.

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
extern "C" {
  fn pthread_mutex_init(mutex: *mut u64, attr: *u8) -> i32

  fn pthread_mutex_destroy(mutex: *mut u64) -> i32

  fn pthread_mutex_lock(mutex: *mut u64) -> i32

  fn pthread_mutex_unlock(mutex: *mut u64) -> i32
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use std::alloc::heap::alloc

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use std::alloc::heap::dealloc

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use std::core::mem::drop_in_place

// glibc 40, musl 40, macOS 56 bytes; the buffer stays 64 bytes.
// Growing it is a compatibility fix, not an optimization.

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub struct Mutex<T> {
  storage: *mut MaybeUninit<[u64; 8]>,
  value: T,
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
impl<T> Mutex<T> {
  pub fn new(value: T) -> Mutex<T> {
    block := unsafe { alloc::<[u64; 8]>(1) }
    init := unsafe { pthread_mutex_init((&mut *block) as *mut u64, 0 as *u8) }
    if init != 0 {
      unsafe { dealloc(block, 1) }
      panic("pthread_mutex_init failed")
    }
    ret Mutex { storage: (&mut *block) as *mut MaybeUninit<[u64; 8]>, value: value }
  }

  fn sys(self: &Self) -> *mut u64 {
    ret self.storage as *mut u64
  }

  fn data_ptr(self: &Self) -> *mut T {
    c := &self.value as *T
    ret c as *mut T
  }

  // Locks the mutex. A thread that already holds it deadlocks, the
  // default recursive behavior pthread_mutex_t ships with being for
  // error-checking mutexes.
  pub fn lock(self: &Self) -> MutexGuard<T> {
    rc := unsafe { pthread_mutex_lock(self.sys()) }
    if rc != 0 {
      panic("pthread_mutex_lock failed")
    }
    ret MutexGuard { storage: self.sys(), data: self.data_ptr() }
  }

  fn drop(self: Self) {
    unsafe { drop_in_place(&mut self.value) }
    _ := unsafe { pthread_mutex_destroy(self.sys()) }
    unsafe { dealloc(&mut *self.storage, 1) }
  }
}

// Unlocks on drop. Hands out the value only while held.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub struct MutexGuard<T> {
  // The mutex's storage, for the unlock.
  pub storage: *mut u64,
  data: *mut T,
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
impl<T> MutexGuard<T> {
  pub fn get(self: &Self) -> &T {
    ret unsafe { &*self.data }
  }

  pub fn get_mut(self: &mut Self) -> &mut T {
    ret unsafe { &mut *self.data }
  }

  fn drop(self: Self) {
    _ := unsafe { pthread_mutex_unlock(self.storage) }
  }
}

#[when(testing && !target.freestanding && (target.os == "linux" || target.os == "darwin"))] {
  #[test]
  fn locked_value_round_trips() {
    m := Mutex::<i32>::new(1i32)
    {
      mut guard := m.lock()
      *guard.get_mut() = 41i32
    }
    guard := m.lock()
    assert(*guard.get() == 41i32, "the second guard sees the first's write")
  }

  #[test]
  fn separate_mutexes_do_not_share_a_lock() {
    a := Mutex::<i32>::new(1i32)
    b := Mutex::<i32>::new(2i32)
    ga := a.lock()
    gb := b.lock()
    assert(*ga.get() == 1i32, "the first mutex holds its value")
    assert(*gb.get() == 2i32, "the second mutex holds its value")
  }

  fn assert(ok: bool, what: str) {
    if !ok {
      panic(what)
    }
  }
}
