// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// `alcy/std/alloc`: the owning pointer.

// A value on the heap, owned by this handle: the destructor ends the
// pointee with `drop_in_place` and releases the block, which is what
// lets a recursive type pass through the indirection. The handle is
// move-only, because a buffer behind an exclusive reference is not a
// value to copy.
//
// The allocator rides in the type: `Box<T>` is `Box<T, Global>`, and a
// box over another allocator spells `Box<T, MyAlloc>`. The block is
// the allocator's handle and moves into `deallocate`, so a released
// block is a moved one. A box holds room for one element, which is at
// least one byte even for a zero-sized `T`, because the block's len is
// also the handle's state: an empty block is a spent handle, one whose
// pointee moved out and whose storage went back.
pub struct Box<T, A: Allocator = Global> {
  block: Block,
  cell: &mut MaybeUninit<T>,
  alloc: A,
}

// The layout of a box's block: room for one element, never zero bytes,
// so a live handle and a spent one are told apart by the block's len
// alone.
fn box_layout<T>() -> Layout {
  if size_of::<T>() == 0 {
    ret Layout::new(1, 1)
  }
  ret element_layout::<T>(1)
}

impl<T, A: Allocator> Box<T, A> {
  // Allocates room for `value` over the allocator it is given and
  // moves it in.
  pub fn new_in(value: T, alloc: A) -> Box<T, A> {
    block := match alloc.allocate(box_layout::<T>()) {
      Result::Ok(block) => block,
      Result::Err(_) => handle_alloc_error(),
    }
    cell := unsafe { &mut *(slice_ptr_mut(block.mem) as *mut MaybeUninit<T>) }
    uninit_write(cell, value)
    ret Box { block: block, cell: cell, alloc: alloc }
  }

  // Borrows the pointee.
  pub fn get(self: &Self) -> &T {
    ret unsafe { uninit_ref(self.cell) }
  }

  pub fn get_mut(mut self: &mut Self) -> &mut T {
    ret unsafe { uninit_assume(self.cell) }
  }

  // Moves the pointee out and releases the block. The handle is spent:
  // the block leaves by exchange rather than by move, since a field of
  // a value that declares drop cannot move out here, and the empty
  // block the handle ends with is the state its own destructor reads.
  pub fn into_inner(mut self: Box<T, A>) -> T {
    value := unsafe { read(uninit_ref(self.cell) as *T) }
    fresh := match self.alloc.allocate(element_layout::<T>(0)) {
      Result::Ok(block) => block,
      Result::Err(_) => handle_alloc_error(),
    }
    old := replace(&mut self.block, fresh)
    unsafe { self.alloc.deallocate(old, box_layout::<T>()) }
    ret value
  }

  pub fn drop(mut self: Box<T, A>) {
    if self.block.mem.len() == 0 {
      // The handle is spent: `into_inner` moved the pointee out and
      // released the block, and this destructor is the one the spent
      // handle ends with.
      ret
    }
    unsafe { drop_in_place::<T>(uninit_assume(self.cell)) }
    unsafe { self.alloc.deallocate(self.block, box_layout::<T>()) }
  }
}

// The default allocator's constructor, on the instantiation the
// omitted argument spells.
impl<T> Box<T, Global> {
  // Allocates room for `value` and moves it in.
  pub fn new(value: T) -> Box<T, Global> {
    ret Box::<T, Global>::new_in(value, Global {})
  }
}

#[when(testing)] {
  #[test]
  fn new_box_holds_initial_value() {
    b := Box::<i32>::new(42)
    assert(*b.get() == 42, "the box reads back the value it was built from")
  }

  #[test]
  fn new_in_takes_the_allocator_it_is_given() {
    b := Box::<i32, Global>::new_in(7, Global {})
    assert(*b.get() == 7, "a box over an explicit allocator holds what it was built from")
  }

  #[test]
  fn get_mut_writes_through_value() {
    mut b := Box::<i32>::new(1)
    slot := b.get_mut()
    *slot = 2
    assert(*b.get() == 2, "the write lands in the box's own value")
  }

  #[test]
  fn into_inner_reads_value_out() {
    b := Box::<i32>::new(7)
    assert(b.into_inner() == 7, "the value comes back out of the handle")
  }

  #[test]
  fn box_carries_nonscalar_value() {
    mut b := Box::<Vec<i32>>::new(Vec::<i32>::new())
    held := b.get_mut()
    held.push(5)
    inner := b.into_inner()
    assert(inner.len() == 1, "the boxed vec keeps what was pushed into it")
  }

  #[test]
  fn box_of_units_moves_and_ends() {
    b := Box::<()>::new(())
    _ := *b.get()
    mut c := Box::<()>::new(())
    slot := c.get_mut()
    _ := *slot
    c.into_inner()
  }

  fn assert(ok: bool, what: str) {
    if !ok {
      panic(what)
    }
  }
}
