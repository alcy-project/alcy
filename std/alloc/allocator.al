// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// `alcy/std/alloc`: the allocator interface, the block it trades in,
// and the default one.

// Why an allocation failed. The value carries nothing: the caller
// knows the layout it asked for, and the allocator knows why it said
// no. A zero-sized struct a caller can construct and return, which is
// what makes `Err` writable by an allocator and exhaustible by none.
pub struct AllocError {}

// One allocation, as the allocator granted it. The slice addresses the
// block and its len is the bytes actually granted - the excess channel,
// since an allocator that rounds a request up says so here, and a
// caller that can use the extra room is free to. The len is never
// smaller than the layout asked for.
pub struct Block {
  pub mem: &mut [MaybeUninit<u8>],
}

// The interface a container's allocator answers. The unit is the byte:
// `layout.size` bytes at `layout.align` alignment, and the returned
// block is uninitialized storage whose len is at least the size asked
// for. The contract is unbounded - a block stays valid until this
// allocator releases it - which is what shuts a scoped pool out: a
// bump allocation dies with its pool, and the checker holds the
// returned block against the pool it was carved from, so the impl
// cannot be written without laundering through unsafe.
//
// `allocate` reports failure as `Err`, so an allocator with a budget -
// a host with a ceiling, a pool nearing its end - can say no without
// ending the process. `deallocate` is unsafe on both sides: the
// implementor owes that a block stays valid and unaliased until it is
// released, and the caller owes that the block came from this
// allocator at this layout and has not been released yet. Implementing
// the spec at all is an `unsafe impl`, the opt-in the keyword on the
// spec demands.
pub unsafe spec Allocator {
  fn allocate(self: &Self, layout: Layout) -> Result<Block, AllocError>

  unsafe fn deallocate(self: &Self, block: Block, layout: Layout)
}

// The default allocator: every byte comes from the compiler's runtime,
// the same one the typed `alloc<T>` intrinsic reaches. An allocation
// the runtime cannot answer ends the process, so this implementation
// returns `Err` for nothing - the failure mode a container's caller
// sees through it is the panic, not the `Err`. A zero-sized struct
// that carries nothing and costs nothing to store.
pub struct Global {}

unsafe impl Allocator for Global {
  fn allocate(self: &Global, layout: Layout) -> Result<Block, AllocError> {
    unsafe { ret Result::Ok(Block { mem: alloc_bytes(layout.size(), layout.align()) }) }
  }

  unsafe fn deallocate(self: &Global, block: Block, layout: Layout) {
    unsafe { dealloc_bytes(block.mem, layout.align()) }
  }
}

// Ends the process when an allocation came back `Err` and the caller
// cannot do without it. std's collections are infallible by contract,
// so this is the one path a budgeted allocator's `Err` takes through
// them; a caller that can proceed without the block matches the `Err`
// itself instead.
pub fn handle_alloc_error() -> !{
  panic("memory allocation failed")
}
