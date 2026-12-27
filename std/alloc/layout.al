// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// `alcy/std/alloc`: the shape of a block an allocator is asked for.

// The byte count and the alignment of one allocation, as one value: an
// allocator takes a layout rather than loose arguments, so the pair
// travels together and the invariants hold at construction instead of
// at every use.
//
// `new` panics when the alignment is not a power of two, the same
// refusal the runtime's own check would make later and closer to the
// mistake's cause.
pub struct Layout {
  size: usize,
  align: usize,
}

impl Layout {
  pub fn new(size: usize, align: usize) -> Layout {
    if align == 0 {
      panic("layout alignment is zero")
    }
    if align & (align - 1) != 0 {
      panic("layout alignment is not a power of two")
    }
    ret Layout { size: size, align: align }
  }

  pub fn size(self: &Self) -> usize {
    ret self.size
  }

  pub fn align(self: &Self) -> usize {
    ret self.align
  }
}
