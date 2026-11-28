// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "codegen/direct/x86_64/regalloc.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "codegen/direct/x86_64/frame.h"
#include "codegen/direct/x86_64/isa.h"
#include "ir/block.h"
#include "ir/common.h"
#include "ir/function.h"
#include "ir/instruction.h"
#include "ir/opcode.h"
#include "ir/operand.h"
#include "ir/register.h"
#include "ir/storage.h"
#include "ir/type.h"
#include "ir/type_util.h"

namespace codegen::direct::x86_64 {

using ir::InstructionIdx;
using ir::RegisterIdx;

std::vector<std::optional<Reg>> allocate_ssa_registers(
    const ir::Storage& storage,
    ir::FunctionIdx function,
    const std::unordered_map<u32, u32>& vreg_of_register,
    u32 vreg_count,
    ir::PointerWidth width) {
  std::vector<std::optional<Reg>> result(vreg_count);
  const auto& state = storage.state();
  if (function.idx >= state.functions.size()) {
    return result;
  }
  const auto& fn = state.functions[function];
  if (fn.blocks.size() == 0) {
    return result;
  }
  const u32 nregs = static_cast<u32>(state.registers.size());
  struct Block {
    u32 begin, end;
    std::vector<bool> defs, uses;
  };
  std::vector<Block> blocks;
  std::vector<u32> use_counts(nregs, 0);
  for (ir::BlockIdx b : fn.blocks) {
    const auto& blk = state.blocks[b];
    Block info{blk.instrs.head().idx, blk.instrs.head().idx + blk.instrs.size(),
               std::vector<bool>(nregs, false),
               std::vector<bool>(nregs, false)};
    for (ir::BlockParamIdx p : blk.block_params) {
      auto r = state.block_params[p].reg;
      if (r.idx < nregs) {
        info.defs[r.idx] = true;
      }
    }
    for (InstructionIdx i : blk.instrs) {
      const auto& inst = state.instrs[i];
      if (inst.dst.is_valid() && inst.dst.idx < nregs) {
        info.defs[inst.dst.idx] = true;
      }
      for (ir::OperandIdx o : inst.operands) {
        const auto& op = state.operands[o];
        if (op.is<RegisterIdx>() && op.as_register().idx < nregs) {
          info.uses[op.as_register().idx] = true;
          ++use_counts[op.as_register().idx];
        }
      }
    }
    blocks.push_back(std::move(info));
  }
  std::vector<u32> pred_count(blocks.size(), 0);
  for (u32 b = 0; b < blocks.size(); ++b) {
    const auto& blk = state.blocks[fn.blocks.head() + b];
    if (blk.instrs.size() == 0) {
      continue;
    }
    const auto& term =
        state.instrs[blk.instrs.head() + (blk.instrs.size() - 1)];
    for (ir::OperandIdx o : term.operands) {
      const auto& op = state.operands[o];
      if (!op.is<ir::BlockIdx>()) {
        continue;
      }
      const u32 t = op.as_block().idx - fn.blocks.head().idx;
      if (t < blocks.size()) {
        ++pred_count[t];
      }
    }
  }

  // entry params
  std::vector<bool> selected(nregs, false);
  std::vector<bool> crosses_call(nregs, false);
  std::vector<bool> entry_param(nregs, false);
  for (ir::BlockParamIdx p : state.blocks[fn.blocks.head()].block_params) {
    auto r = state.block_params[p].reg;
    if (r.idx < nregs) {
      selected[r.idx] = true;
      entry_param[r.idx] = true;
    }
  }
  // block parameters, whose incoming copies are lowered as parallel moves.
  // A phi's copies sit at the end of a predecessor and its uses can follow
  // calls in the loop body, so it must never take a caller-saved register.
  std::vector<bool> block_param(nregs, false);
  for (u32 b = 0; b < blocks.size(); ++b) {
    for (ir::BlockParamIdx p :
         state.blocks[fn.blocks.head() + b].block_params) {
      const auto r = state.block_params[p].reg;
      if (r.idx < nregs) {
        selected[r.idx] = true;
        block_param[r.idx] = true;
      }
    }
  }
  // values with one def and arithmetic uses
  for (u32 r = 0; r < nregs; ++r) {
    if (selected[r]) {
      continue;
    }
    u32 defs = 0;
    for (const Block& b : blocks) {
      if (b.defs[r]) {
        ++defs;
      }
    }
    if (defs == 1) {
      // The single def dominates every use in well-formed SSA. Find its
      // position and the span the value stays live across.
      bool crosses_blocks = false;
      u32 def_at = UINT32_MAX, use_at = UINT32_MAX, last_use = UINT32_MAX;
      u32 def_block = blocks.size();
      for (u32 b = 0; b < blocks.size(); ++b) {
        for (u32 i = blocks[b].begin; i < blocks[b].end; ++i) {
          const auto& inst = state.instrs[InstructionIdx{i}];
          if (inst.dst.is_valid() && inst.dst.idx == r &&
              def_at == UINT32_MAX) {
            def_at = i;
            def_block = b;
          }
          for (ir::OperandIdx o : inst.operands) {
            const auto& op = state.operands[o];
            if (op.is<RegisterIdx>() && op.as_register().idx == r) {
              if (use_at == UINT32_MAX) {
                use_at = i;
              }
              last_use = i;
              if (b != def_block) {
                crosses_blocks = true;
              }
            }
          }
        }
      }
      bool arithmetic = false;
      if (def_at != UINT32_MAX) {
        switch (state.instrs[InstructionIdx{def_at}].op) {
          case ir::Opcode::IntAdd:
          case ir::Opcode::IntSub:
          case ir::Opcode::IntMul:
          case ir::Opcode::IntDiv:
          case ir::Opcode::UintDiv:
          case ir::Opcode::IntRem:
          case ir::Opcode::UintRem:
          case ir::Opcode::And:
          case ir::Opcode::Or:
          case ir::Opcode::Xor:
          case ir::Opcode::ShiftLeft:
          case ir::Opcode::ArithmeticShiftRight:
          case ir::Opcode::LogicalShiftRight:
          case ir::Opcode::Eq:
          case ir::Opcode::Ne:
          case ir::Opcode::Lt:
          case ir::Opcode::Le:
          case ir::Opcode::Gt:
          case ir::Opcode::Ge: arithmetic = true; break;
          default: break;
        }
      }
      if (arithmetic && def_at <= use_at && use_at != UINT32_MAX) {
        // A use in another block may be reached through a loop that
        // passes a call after the last use in layout order.
        crosses_call[r] = crosses_blocks;
        for (u32 i = def_at; i <= last_use; ++i) {
          if (state.instrs[InstructionIdx{i}].op == ir::Opcode::Call) {
            crosses_call[r] = true;
            break;
          }
        }
        selected[r] = true;
      }
    }
  }
  std::vector<std::pair<u32, u32>> candidates;
  for (u32 r = 0; r < nregs; ++r) {
    if (!selected[r]) {
      continue;
    }
    const auto found = vreg_of_register.find(r);
    if (found == vreg_of_register.end() || found->second >= vreg_count) {
      continue;
    }
    const auto type = state.registers[RegisterIdx{r}].type;
    const auto tag = state.types[type.idx].tag;
    if (storage.layout_of(type, width).size != 8 || ir::is_float_type(tag)) {
      continue;
    }
    candidates.emplace_back(use_counts[r], r);
  }
  std::sort(candidates.rbegin(), candidates.rend());
  u32 next = 0;
  for (const auto& candidate : candidates) {
    if (next >= std::size(ALLOCATABLE)) {
      break;
    }
    const u32 r = candidate.second;
    if ((entry_param[r] || block_param[r] || crosses_call[r]) &&
        is_caller_saved(ALLOCATABLE[next])) {
      continue;
    }
    result[vreg_of_register.at(r)] = ALLOCATABLE[next++];
  }
  return result;
}
}  // namespace codegen::direct::x86_64
