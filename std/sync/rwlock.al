// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// `alcy/std/sync`: one writer or many readers at a time.
//
// The rwlock is a `pthread_rwlock_t` behind a pointer, moved freely
// like a `Mutex`. Reads share, writes exclude. Lock order between
// readers and a waiting writer is whatever the C library does; the
// package does not promise fairness.

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
extern "C" {
  fn pthread_rwlock_init(rwlock: *mut u64, attr: *u8) -> i32

  fn pthread_rwlock_destroy(rwlock: *mut u64) -> i32

  fn pthread_rwlock_rdlock(rwlock: *mut u64) -> i32

  fn pthread_rwlock_wrlock(rwlock: *mut u64) -> i32

  fn pthread_rwlock_unlock(rwlock: *mut u64) -> i32
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use std::alloc::heap::alloc

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use std::alloc::heap::dealloc

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use std::core::mem::drop_in_place

// glibc 56, musl 56, macOS 200 bytes; the buffer stays 256 bytes.
// Growing it is a compatibility fix, not an optimization.

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub struct RwLock<T> {
  storage: *mut MaybeUninit<[u64; 32]>,
  value: T,
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
impl<T> RwLock<T> {
  pub fn new(value: T) -> RwLock<T> {
    block := unsafe { alloc::<[u64; 32]>(1) }
    init := unsafe { pthread_rwlock_init((&mut *block) as *mut u64, 0 as *u8) }
    if init != 0 {
      unsafe { dealloc(block, 1) }
      panic("pthread_rwlock_init failed")
    }
    ret RwLock { storage: (&mut *block) as *mut MaybeUninit<[u64; 32]>, value: value }
  }

  fn sys(self: &Self) -> *mut u64 {
    ret self.storage as *mut u64
  }

  fn data_ptr(self: &Self) -> *mut T {
    c := &self.value as *T
    ret c as *mut T
  }

  // A shared lock: many readers may hold it at once.
  pub fn read(self: &Self) -> RwLockReadGuard<T> {
    rc := unsafe { pthread_rwlock_rdlock(self.sys()) }
    if rc != 0 {
      panic("pthread_rwlock_rdlock failed")
    }
    ret RwLockReadGuard { storage: self.sys(), data: self.data_ptr() }
  }

  // An exclusive lock: one writer, no readers.
  pub fn write(self: &Self) -> RwLockWriteGuard<T> {
    rc := unsafe { pthread_rwlock_wrlock(self.sys()) }
    if rc != 0 {
      panic("pthread_rwlock_wrlock failed")
    }
    ret RwLockWriteGuard { storage: self.sys(), data: self.data_ptr() }
  }

  fn drop(self: Self) {
    unsafe { drop_in_place(&mut self.value) }
    _ := unsafe { pthread_rwlock_destroy(self.sys()) }
    unsafe { dealloc(&mut *self.storage, 1) }
  }
}

// Releases the shared lock on drop.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub struct RwLockReadGuard<T> {
  storage: *mut u64,
  data: *mut T,
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
impl<T> RwLockReadGuard<T> {
  pub fn get(self: &Self) -> &T {
    ret unsafe { &*self.data }
  }

  fn drop(self: Self) {
    _ := unsafe { pthread_rwlock_unlock(self.storage) }
  }
}

// Releases the exclusive lock on drop.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub struct RwLockWriteGuard<T> {
  storage: *mut u64,
  data: *mut T,
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
impl<T> RwLockWriteGuard<T> {
  pub fn get(self: &Self) -> &T {
    ret unsafe { &*self.data }
  }

  pub fn get_mut(self: &mut Self) -> &mut T {
    ret unsafe { &mut *self.data }
  }

  fn drop(self: Self) {
    _ := unsafe { pthread_rwlock_unlock(self.storage) }
  }
}

#[when(testing && !target.freestanding && (target.os == "linux" || target.os == "darwin"))] {
  #[test]
  fn readers_can_share_the_lock() {
    rw := RwLock::<i32>::new(7i32)
    first := rw.read()
    second := rw.read()
    assert(*first.get() == 7i32, "the first reader sees the value")
    assert(*second.get() == 7i32, "the second reader sees it too")
  }

  #[test]
  fn a_writer_sees_the_prior_value() {
    rw := RwLock::<i32>::new(7i32)
    {
      mut guard := rw.write()
      *guard.get_mut() = 9i32
    }
    guard := rw.read()
    assert(*guard.get() == 9i32, "the write landed before the read")
  }

  fn assert(ok: bool, what: str) {
    if !ok {
      panic(what)
    }
  }
}
