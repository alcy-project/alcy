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
    ir::PointerWidth width,
    u64 asm_clobbers) {
  std::vector<std::optional<Reg>> result(vreg_count);
  const auto& state = storage.state();
  if (function.idx >= state.functions.size()) {
    return result;
  }
  const auto& fn = state.functions[function];
  if (fn.blocks.size() == 0) {
    return result;
  }
  // The registers this function touches, in first-touch order, with the
  // per-register facts and flags the single-def decision needs, gathered
  // by the one walk over the function's instructions. Nothing is sized by
  // the package's register count.
  std::vector<RegisterIdx> touched;
  std::unordered_map<u32, u32> local_of_register;
  struct RegFacts {
    u32 def_count = 0;
    u32 def_at = UINT32_MAX;
    u32 use_at = UINT32_MAX;
    u32 last_use = UINT32_MAX;
    u32 def_block = 0;
    bool crosses_blocks = false;
  };
  std::vector<RegFacts> facts;
  std::vector<u32> use_counts;
  // Bytes, not bits: the flags are pushed per touched register, and a
  // bit vector's push packs and unpacks words for each one.
  std::vector<u8> selected;
  std::vector<u8> crosses_call;
  std::vector<u8> entry_param;
  std::vector<u8> block_param;
  const auto touch = [&](const RegisterIdx reg) -> RegFacts& {
    const auto found = local_of_register.find(reg.idx);
    if (found != local_of_register.end()) {
      return facts[found->second];
    }
    const u32 local = static_cast<u32>(touched.size());
    local_of_register.emplace(reg.idx, local);
    const usize reserve_hint = 64;
    if (touched.size() == 0) {
      touched.reserve(reserve_hint);
      facts.reserve(reserve_hint);
      use_counts.reserve(reserve_hint);
      selected.reserve(reserve_hint);
      crosses_call.reserve(reserve_hint);
      entry_param.reserve(reserve_hint);
      block_param.reserve(reserve_hint);
    }
    touched.push_back(reg);
    facts.emplace_back();
    use_counts.push_back(0);
    selected.push_back(false);
    crosses_call.push_back(false);
    entry_param.push_back(false);
    block_param.push_back(false);
    return facts.back();
  };
  u32 position = 0;
  u32 block_count = 0;
  // The call sites, in instruction order: the crosses-a-call check
  // binary-searches this instead of rescanning the span per candidate.
  std::vector<u32> calls;
  struct Block {
    u32 begin, end;
  };
  std::vector<Block> blocks;
  blocks.reserve(fn.blocks.size());
  for (ir::BlockIdx b : fn.blocks) {
    const auto& blk = state.blocks[b];
    blocks.push_back(Block{blk.instrs.head().idx,
                           blk.instrs.head().idx + blk.instrs.size()});
    for (ir::BlockParamIdx p : blk.block_params) {
      auto r = state.block_params[p].reg;
      RegFacts& fact = touch(r);
      ++fact.def_count;
      if (fact.def_at == UINT32_MAX) {
        fact.def_at = position;
        fact.def_block = block_count;
      }
    }
    for (InstructionIdx i : blk.instrs) {
      const auto& inst = state.instrs[i];
      if (inst.op == ir::Opcode::Call) {
        calls.push_back(position);
      }
      if (inst.dst.is_valid()) {
        RegFacts& fact = touch(inst.dst);
        ++fact.def_count;
        if (fact.def_at == UINT32_MAX) {
          fact.def_at = position;
          fact.def_block = block_count;
        }
      }
      for (ir::OperandIdx o : inst.operands) {
        const auto& op = state.operands[o];
        if (!op.is<RegisterIdx>()) {
          continue;
        }
        RegFacts& fact = touch(op.as_register());
        ++use_counts[local_of_register.at(op.as_register().idx)];
        if (fact.use_at == UINT32_MAX) {
          fact.use_at = position;
        }
        fact.last_use = position;
        if (fact.def_at == UINT32_MAX || fact.def_block != block_count) {
          // A use before the first def in scan order sits on a loop back
          // edge laid out ahead of the def; either way the value lives
          // across blocks.
          fact.crosses_blocks = true;
        }
      }
      ++position;
    }
    ++block_count;
  }
  for (ir::BlockParamIdx p : state.blocks[fn.blocks.head()].block_params) {
    auto r = state.block_params[p].reg;
    const u32 local = local_of_register.at(r.idx);
    selected[local] = true;
    entry_param[local] = true;
  }
  for (u32 b = 0; b < blocks.size(); ++b) {
    for (ir::BlockParamIdx p :
         state.blocks[fn.blocks.head() + b].block_params) {
      const auto r = state.block_params[p].reg;
      const u32 local = local_of_register.at(r.idx);
      selected[local] = true;
      block_param[local] = true;
    }
  }
  // values with one def and arithmetic uses
  for (u32 local = 0; local < touched.size(); ++local) {
    if (selected[local]) {
      continue;
    }
    const RegFacts& fact = facts[local];
    if (fact.def_count == 1) {
      bool arithmetic = false;
      if (fact.def_at != UINT32_MAX) {
        switch (state.instrs[InstructionIdx{fact.def_at}].op) {
          case ir::Opcode::IntAdd:
          case ir::Opcode::IntSub:
          case ir::Opcode::IntMul:
          case ir::Opcode::IntDiv:
          case ir::Opcode::UintDiv:
          case ir::Opcode::IntRem:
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
      if (arithmetic && fact.def_at <= fact.use_at &&
          fact.use_at != UINT32_MAX) {
        crosses_call[local] = fact.crosses_blocks;
        const auto call =
            std::lower_bound(calls.begin(), calls.end(), fact.def_at);
        crosses_call[local] = crosses_call[local] ||
                              (call != calls.end() && *call <= fact.last_use);
        selected[local] = true;
      }
    }
  }
  std::vector<std::pair<u32, u32>> candidates;
  for (u32 local = 0; local < touched.size(); ++local) {
    if (!selected[local]) {
      continue;
    }
    const RegisterIdx r = touched[local];
    const auto found = vreg_of_register.find(r.idx);
    if (found == vreg_of_register.end() || found->second >= vreg_count) {
      continue;
    }
    const auto type = state.registers[r].type;
    const auto tag = state.types[type.idx].tag;
    if (storage.layout_of(type, width).size != 8 || ir::is_float_type(tag)) {
      continue;
    }
    candidates.emplace_back(use_counts[local], r.idx);
  }
  std::sort(candidates.rbegin(), candidates.rend());
  u32 next = 0;
  for (const auto& candidate : candidates) {
    // A register an inline asm may clobber can never host a pinned
    // value, in this or any later assignment.
    while (next < std::size(ALLOCATABLE) &&
           (asm_clobbers & (1ull << static_cast<u8>(ALLOCATABLE[next])))) {
      ++next;
    }
    if (next >= std::size(ALLOCATABLE)) {
      break;
    }
    const u32 r = candidate.second;
    const u32 local = local_of_register.at(r);
    if ((entry_param[local] || block_param[local] || crosses_call[local]) &&
        is_caller_saved(ALLOCATABLE[next])) {
      continue;
    }
    result[vreg_of_register.at(r)] = ALLOCATABLE[next++];
  }
  return result;
}
}  // namespace codegen::direct::x86_64
