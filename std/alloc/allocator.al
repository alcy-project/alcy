// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// `alcy/std/alloc`: the allocator interface, and the default one.

// Why an allocation failed. The value carries nothing: the caller
// knows the layout it asked for, and the allocator knows why it said
// no. A zero-sized struct a caller can construct and return, which is
// what makes `Err` writable by an allocator and exhaustible by none.
pub struct AllocError {}

// The interface a container's allocator answers. The unit is the byte:
// `layout.size` bytes at `layout.align` alignment, and the returned
// reference addresses the first of them as uninitialized storage.
//
// `allocate` reports failure as `Err`, so an allocator with a budget -
// an arena with a fixed pool, a host with a ceiling - can say no
// without ending the process. `deallocate` is unsafe because the
// pointer must be one this allocator handed out for this same layout:
// a block ends where its allocator says, and lying about the layout
// is undefined behavior.
pub spec Allocator {
  fn allocate(self: &Self, layout: Layout) -> Result<&mut MaybeUninit<u8>, AllocError>

  unsafe fn deallocate(self: &Self, ptr: &mut MaybeUninit<u8>, layout: Layout)
}

// The default allocator: every byte comes from the compiler's runtime,
// the same one the typed `alloc<T>` intrinsic reaches. An allocation
// the runtime cannot answer ends the process, so this implementation
// returns `Err` for nothing - the failure mode a container's caller
// sees through it is the panic, not the `Err`.
pub struct Global {}

impl Allocator for Global {
  fn allocate(self: &Global, layout: Layout) -> Result<&mut MaybeUninit<u8>, AllocError> {
    unsafe { ret Result::Ok(alloc_bytes(layout.size(), layout.align())) }
  }

  unsafe fn deallocate(self: &Global, ptr: &mut MaybeUninit<u8>, layout: Layout) {
    unsafe { dealloc_bytes(ptr, layout.size(), layout.align()) }
  }
}
