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

// The layout of room for `n` elements of `T`: the count times the
// element's size at its alignment. A wrapped count would name a far
// smaller block than the container records, so the multiplication is
// refused before the allocator sees it.
pub fn element_layout<T>(n: usize) -> Layout {
  limit := wrapping_sub(0 as usize, 1 as usize)
  if size_of::<T>() > 1 && n > limit / size_of::<T>() {
    panic("capacity overflow")
  }
  ret Layout::new(n * size_of::<T>(), align_of::<T>())
}
