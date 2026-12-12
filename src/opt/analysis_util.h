// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <unordered_map>
#include <utility>
#include <vector>

#include "ir/common.h"
#include "ir/instruction.h"
#include "ir/opcode.h"
#include "ir/operand.h"
#include "ir/storage.h"

namespace opt::detail {

using ir::BlockIdx;
using ir::BlockIdxRange;
using ir::InstructionIdx;
using ir::OperandIdx;
using ir::RegisterIdx;

// A function's blocks occupy one contiguous range, so a block's local
// number is an offset rather than a table indexed by its global id.
// Returns `blocks.size()` for a block outside that range.
inline u32 local_index(const BlockIdxRange& blocks, BlockIdx block) {
  const u32 count = static_cast<u32>(blocks.size());
  if (!block.is_valid() || block.idx < blocks.head().idx) {
    return count;
  }
  const u32 offset = block.idx - blocks.head().idx;
  return offset < count ? offset : count;
}

// Iterative dominator sets over one function's blocks. A block with no
// predecessors is treated as its own only dominator, so blocks outside
// the reachable region never claim to dominate anything else.
inline std::vector<std::vector<bool>> dominators(
    u32 count,
    const std::vector<std::vector<u32>>& preds) {
  std::vector<std::vector<bool>> dom(count, std::vector<bool>(count, true));
  for (u32 b = 0; b < count; ++b) {
    dom[b][b] = true;
  }
  // Iterate downward from "all blocks": an intersection only ever
  // shrinks. The entry is the exception; it starts as itself alone.
  if (count != 0) {
    dom[0].assign(count, false);
    dom[0][0] = true;
  }
  bool changed = true;
  while (changed) {
    changed = false;
    for (u32 b = 1; b < count; ++b) {
      std::vector<bool> next(count, false);
      if (preds[b].empty()) {
        next[b] = true;
      } else {
        next.assign(count, true);
        for (const u32 p : preds[b]) {
          for (u32 i = 0; i < count; ++i) {
            next[i] = next[i] && dom[p][i];
          }
        }
        next[b] = true;
      }
      if (next != dom[b]) {
        dom[b] = std::move(next);
        changed = true;
      }
    }
  }
  return dom;
}

inline std::vector<std::vector<u32>> predecessors(const ir::StorageState& state,
                                                  const BlockIdxRange& blocks) {
  const u32 count = static_cast<u32>(blocks.size());
  std::vector<std::vector<u32>> preds(count);
  for (u32 i = 0; i < count; ++i) {
    const BlockIdx block = blocks.head() + i;
    for (InstructionIdx idx : state.blocks[block].instrs) {
      const ir::Instruction& inst = state.instrs[idx];
      if (inst.op != ir::Opcode::CondBr && inst.op != ir::Opcode::Br) {
        continue;
      }
      for (OperandIdx operand : inst.operands) {
        const ir::Operand& op = state.operands[operand];
        if (!op.is<BlockIdx>()) {
          continue;
        }
        const u32 target = local_index(blocks, op.as_block());
        if (target < count) {
          preds[target].push_back(i);
        }
      }
    }
  }
  return preds;
}

}  // namespace opt::detail
