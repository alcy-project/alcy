// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// `alcy/std/sync`: one or more senders, one receiver.
//
// The channel is unbounded: `send` never blocks on capacity, only on
// the shared mutex, so a producer outrunning the consumer grows the
// queue without limit. That is the caller's budget to spend.
//
// Every handle holds one reference to the shared block; the last
// handle to drop releases it. The receiver is not cloneable; cloning
// the sender is. A send on a channel whose receiver is gone is
// refused with the value back, so nothing is silently lost.

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use std::alloc::heap::alloc

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use std::alloc::heap::dealloc

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use std::core::mem::drop_in_place

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use std::alloc::heap::uninit_write

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use std::alloc::vec::Vec

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use package::condvar::Condvar

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use package::mutex::Mutex

// The payload a refused send hands back.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub struct SendError<T> {
  pub value: T,
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
struct Inner<T> {
  // A two-stack queue: pushes land on `back`, pops drain `front`,
  // refilling it from `back` when empty. Amortized O(1) per send and
  // per receive, without eviction games.
  front: Vec<T>,
  back: Vec<T>,
  senders: u64,
  receiver_dropped: bool,
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
struct Shared<T> {
  inner: Mutex<Inner<T>>,
  ready: Condvar,
}

// One half of a channel. Cloning a `Sender` makes another handle to
// the same channel; the queue is FIFO across clones.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub struct Sender<T> {
  shared: *mut Shared<T>,
}

// The receiving half. Not Clone: one receiver drains the queue.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub struct Receiver<T> {
  shared: *mut Shared<T>,
}

// Runs the block's destructors in place and releases its storage.
// Callers must have already established that no live handle remains.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
fn destroy_shared<T>(shared: *mut Shared<T>) {
  unsafe { drop_in_place(&mut *shared) }
  unsafe { dealloc(&mut *(shared as *mut MaybeUninit<Shared<T>>), 1) }
}

// Creates a channel and both of its ends.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub fn channel<T>() -> (Sender<T>, Receiver<T>) {
  shared := unsafe { alloc::<Shared<T>>(1) }
  uninit_write(
    shared,
    Shared {
      inner: Mutex::<Inner<T>>::new(
        Inner {
          front: Vec::<T>::new(),
          back: Vec::<T>::new(),
          senders: 1,
          receiver_dropped: false,
        }
      ),
      ready: Condvar::new(),
    },
  )
  ptr := (&mut *shared) as *mut Shared<T>
  ret (Sender { shared: ptr }, Receiver { shared: ptr })
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
impl<T> Sender<T> {
  // A new handle to the same channel.
  pub fn clone(self: &Self) -> Sender<T> {
    s := unsafe { &*self.shared }
    mut guard := s.inner.lock()
    mut inner := guard.get_mut()
    inner.senders += 1
    ret Sender { shared: self.shared }
  }

  // Queues `value`, or refuses it when the receiver is gone.
  pub fn send(self: &Self, value: T) -> Result<(), SendError<T>> {
    s := unsafe { &*self.shared }
    mut guard := s.inner.lock()
    if guard.get().receiver_dropped {
      ret Result::Err(SendError { value: value })
    }
    mut inner := guard.get_mut()
    inner.back.push(value)
    s.ready.notify_one()
    ret Result::Ok(())
  }

  fn drop(self: Self) {
    shared := self.shared
    s := unsafe { &*shared }
    mut last := false
    {
      mut guard := s.inner.lock()
      mut inner := guard.get_mut()
      inner.senders -= 1
      if inner.senders == 0 {
        s.ready.notify_all()
      }
      last = inner.senders == 0 && inner.receiver_dropped
    }
    if last {
      destroy_shared(shared)
    }
  }
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
impl<T> Receiver<T> {
  // Takes the next value, or waits for one. `None` means every sender
  // is gone and the queue is empty; the channel is finished.
  pub fn recv(self: &Self) -> Option<T> {
    s := unsafe { &*self.shared }
    mut guard := s.inner.lock()
    loop {
      mut inner := guard.get_mut()
      if inner.front.is_empty() {
        while !inner.back.is_empty() {
          item := inner.back.pop()
          match item {
            Option::Some(v) => {
              inner.front.push(v)
            }
            Option::None => {}
          }
        }
      }
      match inner.front.pop() {
        Option::Some(v) => {
          ret Option::Some(v)
        }
        Option::None => {}
      }
      if inner.senders == 0 {
        ret Option::None
      }
      guard = s.ready.wait(guard)
    }
  }

  fn drop(self: Self) {
    shared := self.shared
    s := unsafe { &*shared }
    mut last := false
    {
      mut guard := s.inner.lock()
      mut inner := guard.get_mut()
      inner.receiver_dropped = true
      last = inner.senders == 0
    }
    if last {
      destroy_shared(shared)
    }
  }
}

#[when(testing && !target.freestanding && (target.os == "linux" || target.os == "darwin"))] {
  #[test]
  fn values_come_out_in_order() {
    (sender, receiver) := channel::<i32>()
    sender.send(1i32).or_panic("first send")
    sender.send(2i32).or_panic("second send")
    sender.send(3i32).or_panic("third send")
    assert(receiver.recv().or_panic("first receive") == 1i32, "values arrive in order")
    assert(receiver.recv().or_panic("second receive") == 2i32, "values arrive in order")
    assert(receiver.recv().or_panic("third receive") == 3i32, "values arrive in order")
  }

  #[test]
  fn recv_reports_the_end_when_senders_drop() {
    (sender, receiver) := channel::<i32>()
    {
      confined := sender
      confined.send(7i32).or_panic("send")
    }
    assert(receiver.recv().or_panic("the queued value arrives") == 7i32, "the queued value arrives")
    match receiver.recv() {
      Option::None => {}
      Option::Some(_) => panic("nothing remains once the sender is gone"),
    }
  }

  #[test]
  fn send_fails_after_the_receiver_drops() {
    (sender, receiver) := channel::<i32>()
    {
      confined := receiver
    }
    match sender.send(9i32) {
      Result::Ok(_) => panic("send succeeds only while a receiver lives"),
      Result::Err(e) => assert(e.value == 9i32, "the refused value comes back"),
    }
  }

  #[test]
  fn cloned_senders_all_feed_the_one_receiver() {
    (sender, receiver) := channel::<i32>()
    {
      clone := sender.clone()
      clone.send(1i32).or_panic("send from the clone")
    }
    sender.send(2i32).or_panic("send from the original")
    {
      confined := sender
    }
    assert(receiver.recv().or_panic("the clone's value") == 1i32, "the first value arrived")
    assert(receiver.recv().or_panic("the original's value") == 2i32, "the second value arrived")
    match receiver.recv() {
      Option::None => {}
      Option::Some(_) => panic("the channel is drained"),
    }
  }

  fn assert(ok: bool, what: str) {
    if !ok {
      panic(what)
    }
  }
}
