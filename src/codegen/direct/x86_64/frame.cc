// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "codegen/direct/x86_64/frame.h"

#include <iterator>
#include <variant>

#include "codegen/direct/x86_64/isa.h"
#include "codegen/direct/x86_64/minst.h"
#include "debug/dcheck.h"
#include "fpag/base/numeric.h"
#include "ir/common.h"
#include "ir/storage.h"
#include "ir/type.h"

namespace codegen::direct::x86_64 {

namespace {

u64 align_up(const u64 value, const u64 align) {
  return align <= 1 ? value : (value + align - 1) / align * align;
}

// Whether a value of this width extends itself with its sign when it
// reaches a register. Only the narrow signed types do: a wider one
// already fills the register it rides in.
bool is_signed_narrow(const ir::TypeTag tag, const u64 size) {
  const bool narrow = size == 1 || size == 2;
  switch (tag) {
    case ir::TypeTag::I8:
    case ir::TypeTag::I16: return narrow;
    default: return false;
  }
}

}  // namespace

Frame layout_frame(const Body& body,
                   const ir::Storage& storage,
                   const ir::PointerWidth width) {
  Frame frame;
  frame.vreg_disp.assign(body.vreg_types.size(), 0);
  frame.vreg_size.assign(body.vreg_types.size(), 0);
  frame.vreg_signed.assign(body.vreg_types.size(), false);
  frame.vreg_pointee.assign(body.vreg_types.size(), Frame::NO_POINTEE);

  // The cursor counts bytes below `rbp`; a slot at cursor `c` holding `n`
  // bytes occupies `[-(c + n), -c)`. The prologue saves the borrowed
  // registers with pushes at the top of this area, so reserve it before
  // any value slot is placed.
  u64 cursor = 0;
  for (const auto& assigned : body.vreg_reg) {
    if (!assigned.has_value()) {
      continue;
    }
    const Reg value = assigned.value_or(Reg::Rax);
    for (u32 k = 0; k < std::size(ALLOCATABLE); ++k) {
      if (ALLOCATABLE[k] == value) {
        frame.allocatable_mask |= 1u << k;
      }
    }
  }
  for (const MInst& inst : body.insts) {
    for (u32 k = 0; k < inst.count; ++k) {
      if (!std::holds_alternative<Reg>(inst.ops[k])) {
        continue;
      }
      for (u32 a = 0; a < std::size(ALLOCATABLE); ++a) {
        if (ALLOCATABLE[a] == std::get<Reg>(inst.ops[k])) {
          frame.allocatable_mask |= 1u << a;
        }
      }
    }
    // An instruction may write a register its operands do not name (inline
    // asm clobbers); such a register still needs its caller's value saved.
    for (u32 a = 0; a < std::size(ALLOCATABLE); ++a) {
      if ((inst.extra_def & (1ull << static_cast<u8>(ALLOCATABLE[a]))) != 0) {
        frame.allocatable_mask |= 1u << a;
      }
    }
  }
  frame.uses_allocatable = frame.allocatable_mask != 0;
  if (frame.uses_allocatable) {
    cursor += ALLOCATABLE_SAVE_BYTES;
  }
  for (const Body::Alloca& alloca : body.allocas) {
    DCHECK(alloca.vreg < body.vreg_types.size());
    // An empty allocation still needs a distinct address; otherwise
    // two zero-length arrays collapse onto one stack location.
    cursor =
        align_up(cursor, alloca.align) + (alloca.size == 0 ? 1 : alloca.size);
    frame.vreg_pointee[alloca.vreg] = static_cast<i32>(-cursor);
  }
  for (u32 at = 0; at < body.vreg_types.size(); ++at) {
    // A vreg an `alloca` defines is its storage's address, rematerialized
    // at every use; it needs no slot of its own.
    if (frame.vreg_pointee[at] != Frame::NO_POINTEE) {
      continue;
    }
    const ir::TypeIdx type{body.vreg_types[at]};
    const ir::TypeTag tag = storage.types()[type.idx].tag;
    const ir::TypeLayout layout = storage.layout_of(type, width);
    cursor = align_up(cursor, layout.align) + layout.size;
    frame.vreg_size[at] = static_cast<u32>(layout.size);
    frame.vreg_signed[at] = is_signed_narrow(tag, layout.size);
    frame.vreg_disp[at] = static_cast<i32>(-cursor);
  }
  // Two callee-saved XMM registers are borrowed as float scratch. A body
  // without a float neither borrows nor saves them.
  for (const u32 raw : body.vreg_types) {
    const ir::TypeTag tag = storage.types()[ir::TypeIdx(raw)].tag;
    if (tag == ir::TypeTag::F32 || tag == ir::TypeTag::F64) {
      frame.uses_xmm = true;
    }
  }
  for (const MInst& inst : body.insts) {
    switch (inst.op) {
      case MOp::Fadd:
      case MOp::Fsub:
      case MOp::Fmul:
      case MOp::Fdiv:
      case MOp::Fcom:
      case MOp::CvtI2F:
      case MOp::CvtF2I:
      case MOp::Movdqu: frame.uses_xmm = true; break;
      default: break;
    }
  }
  if (frame.uses_xmm) {
    cursor = align_up(cursor, 16) + 32;
    frame.xmm_save_disp = -static_cast<i32>(cursor);
  }
  // Outgoing arguments occupy the lowest bytes, where rsp points, and
  // are padded to keep the frame aligned at every call.
  cursor = align_up(cursor, 16) + align_up(body.outgoing, 16);
  frame.size = static_cast<u32>(cursor);
  return frame;
}

}  // namespace codegen::direct::x86_64
