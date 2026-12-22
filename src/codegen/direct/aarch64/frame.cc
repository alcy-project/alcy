// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "codegen/direct/aarch64/frame.h"

#include <algorithm>
#include <iterator>
#include <variant>

#include "codegen/direct/aarch64/isa.h"
#include "codegen/direct/aarch64/minst.h"

namespace codegen::direct::aarch64 {
namespace {

// Whether an operand names one of the callee-saved registers, either
// directly or as the base of a memory reference.
bool names(const Operand& operand, const Reg reg) {
  if (const Reg* named = std::get_if<Reg>(&operand); named != nullptr) {
    return *named == reg;
  }
  if (const Mem* mem = std::get_if<Mem>(&operand);
      mem != nullptr && mem->base.has_value()) {
    if (const Reg* named = std::get_if<Reg>(&*mem->base);
        named != nullptr && *named == reg) {
      return true;
    }
  }
  return false;
}

}  // namespace

Frame layout_frame(const Body& body) {
  Frame frame;
  frame.save_reg.assign(std::size(SAVED_REGS), false);
  // The frame pointer is the root of the walk, so its slot is always
  // written, and so is the indirect-result holder's: the entry writes
  // it before any instruction the scan could see names it. The link
  // register's slot is always written too: the panic walk reads the
  // return address at the innermost frame, and the panic body itself
  // holds no call for the scan to see.
  for (u32 i = 0; i < frame.save_reg.size(); ++i) {
    frame.save_reg[i] = SAVED_REGS[i] == FP || SAVED_REGS[i] == LR ||
                        SAVED_REGS[i] == SRET_HOLD;
  }
  for (const MInst& inst : body.insts) {
    if (inst.op == MOp::Bl || inst.op == MOp::Blr) {
      frame.save_reg[0] = true;
    }
    for (u32 k = 0; k < inst.count; ++k) {
      for (u32 i = 0; i < frame.save_reg.size(); ++i) {
        if (!frame.save_reg[i] && names(inst.ops[k], SAVED_REGS[i])) {
          frame.save_reg[i] = true;
        }
      }
    }
    // An instruction may write a register its operands do not name (inline
    // asm clobbers); such a register still needs its caller's value saved.
    for (u32 i = 0; i < frame.save_reg.size(); ++i) {
      if ((inst.extra_def & (1ull << static_cast<u8>(SAVED_REGS[i]))) != 0) {
        frame.save_reg[i] = true;
      }
    }
  }
  frame.vreg_size = body.vreg_sizes;
  frame.vreg_disp.resize(frame.vreg_size.size(), 0);
  frame.vreg_signed = body.vreg_signed;
  frame.vreg_float = body.vreg_float;
  frame.outgoing = body.outgoing;
  // Arguments past the registers are written at sp+0..outgoing by the
  // caller, so the bottom of this frame must stay free for them.
  u64 cursor = frame.outgoing;
  for (u32 at = 0; at < frame.vreg_size.size(); ++at) {
    const u64 size = (std::max<u64>(frame.vreg_size[at], 8) + 7) & ~7ull;
    frame.vreg_disp[at] = static_cast<i32>(cursor);
    cursor += size;
  }
  // Words for the caller's registers the backend borrows; the frame
  // stays 16-byte aligned.
  cursor += SAVE_AREA_BYTES;
  frame.size = static_cast<u32>((cursor + 15) & ~15ull);
  return frame;
}

}  // namespace codegen::direct::aarch64
