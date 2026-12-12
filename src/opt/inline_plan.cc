// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "opt/inline_plan.h"

#include <vector>

#include "ir/common.h"
#include "ir/function.h"
#include "ir/instruction.h"
#include "ir/opcode.h"
#include "ir/operand.h"
#include "ir/storage.h"
#include "opt/analysis_util.h"
#include "opt/table.h"

namespace opt {
namespace {

using ir::BlockIdxRange;
using ir::FunctionIdx;
using ir::InstructionIdx;

// A callee this large with this many callers is worth keeping out of
// line only when it actually contains nested loops; a flat function of
// the same size lets the backend's own cost model decide.
inline constexpr u32 NOINLINE_MIN_BLOCKS = 32;
inline constexpr u32 NOINLINE_MIN_CALLERS = 3;

bool has_nested_loops(const ir::StorageState& state,
                      const BlockIdxRange& blocks) {
  const u32 count = static_cast<u32>(blocks.size());
  const std::vector<std::vector<u32>> preds =
      detail::predecessors(state, blocks);
  const std::vector<std::vector<bool>> dom = detail::dominators(count, preds);

  // A back edge names a loop header: its target dominates the source.
  std::vector<u32> headers;
  for (u32 block = 0; block < count; ++block) {
    for (const u32 pred : preds[block]) {
      if (dom[block][pred]) {
        headers.push_back(block);
        break;
      }
    }
  }
  // Dominance alone also orders side-by-side loops, so compare the
  // natural loop bodies: one loop is nested only when every block of
  // its body belongs to the other's.
  const auto natural_loop = [&](u32 header) {
    std::vector<bool> body(count, false);
    body[header] = true;
    bool changed = true;
    while (changed) {
      changed = false;
      for (u32 block = 0; block < count; ++block) {
        if (!body[block]) {
          continue;
        }
        for (const u32 pred : preds[block]) {
          if (dom[header][pred] && !body[pred]) {
            body[pred] = true;
            changed = true;
          }
        }
      }
    }
    return body;
  };
  std::vector<std::vector<bool>> bodies;
  bodies.reserve(headers.size());
  for (const u32 header : headers) {
    bodies.push_back(natural_loop(header));
  }
  for (u32 i = 0; i < headers.size(); ++i) {
    for (u32 j = 0; j < headers.size(); ++j) {
      if (i == j) {
        continue;
      }
      bool inside = true;
      for (u32 block = 0; block < count; ++block) {
        if (bodies[j][block] && !bodies[i][block]) {
          inside = false;
          break;
        }
      }
      if (inside) {
        return true;
      }
    }
  }
  return false;
}

}  // namespace

void analyze_inline_plan(const ir::Storage& storage, OptimizationTable& table) {
  const ir::StorageState& state = storage.state();
  std::vector<u32> callers(state.functions.size(), 0);
  for (InstructionIdx idx : state.instrs.idx_range()) {
    const ir::Instruction& inst = state.instrs[idx];
    if (inst.op != ir::Opcode::Call || inst.operands.empty()) {
      continue;
    }
    const ir::Operand& callee = state.operands[inst.operands.head()];
    if (callee.is<FunctionIdx>()) {
      ++callers[callee.as_function().idx];
    }
  }
  for (FunctionIdx fn : state.functions.idx_range()) {
    const BlockIdxRange& blocks = state.functions[fn].blocks;
    if (static_cast<u32>(blocks.size()) <= NOINLINE_MIN_BLOCKS ||
        callers[fn.idx] < NOINLINE_MIN_CALLERS) {
      continue;
    }
    if (has_nested_loops(state, blocks)) {
      table.add_inline({fn, InlineDecision::Never});
    }
  }
}

}  // namespace opt
