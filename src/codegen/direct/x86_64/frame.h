// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <iterator>
#include <vector>

#include "codegen/direct/x86_64/isa.h"
#include "codegen/direct/x86_64/minst.h"
#include "fpag/base/numeric.h"
#include "ir/storage.h"
#include "ir/type.h"

namespace codegen::direct::x86_64 {

constexpr Reg ALLOCATABLE[] = {Reg::Rbx, Reg::R12, Reg::R13, Reg::R14,
                               Reg::R15, Reg::R8,  Reg::R9};
constexpr u32 ALLOCATABLE_SAVE_BYTES = 8 * std::size(ALLOCATABLE);

// The frame one body occupies: where every vreg's slot sits below `rbp`,
// and how many bytes the entry has to reserve. Layout runs before
// allocation and is a pure function of the body and its types, so a
// change here is visible in the object and in nothing else.
struct Frame {
  // Total bytes below `rbp`, a multiple of 16 so a call's stack stays
  // aligned.
  u32 size = 0;
  // Whether any value or operation needs the two borrowed XMM scratch
  // registers. A body without floats need not save or restore them.
  bool uses_xmm = false;
  bool uses_allocatable = false;
  u32 allocatable_mask = 0;
  // Displacement of the highest byte in the borrowed GPR and XMM save
  // areas. The GPR area holds one word per allocatable register; the XMM
  // area holds two 16-byte scratch registers.
  i32 gpr_save_disp = 0;
  i32 xmm_save_disp = 0;
  // One entry per vreg: the slot's displacement from `rbp`, always
  // negative.
  std::vector<i32> vreg_disp;
  // One entry per vreg: the bytes the slot holds. A slot wider than a
  // register moves as bytes, which is what an aggregate is.
  std::vector<u32> vreg_size;
  // One entry per vreg: whether the value is signed, which is what a
  // narrow read uses to extend itself. A signed byte reads as -128, not
  // as 128, or the compare against it lies.
  std::vector<bool> vreg_signed;
  // For a vreg an `alloca` defines, the displacement of the storage it
  // addresses. `NO_POINTEE` for a vreg that holds an ordinary value.
  static constexpr i32 NO_POINTEE = -0x7fffffff - 1;
  std::vector<i32> vreg_pointee;
};

// Lays the frame out from the body's slot requests. Every `alloca` gets
// its own storage whether or not the block that names it runs more than
// once: a slot in a loop body is reserved once, at the entry, or the
// stack walks down one slot per turn.
[[nodiscard]] Frame layout_frame(const Body& body,
                                 const ir::Storage& storage,
                                 ir::PointerWidth width);

}  // namespace codegen::direct::x86_64
