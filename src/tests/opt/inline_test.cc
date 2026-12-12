// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <utility>

#include "doctest/doctest.h"
#include "ir/common.h"
#include "ir/function.h"
#include "ir/opcode.h"
#include "ir/seq_builder.h"
#include "ir/storage.h"
#include "ir/storage_builder.h"
#include "ir/type.h"
#include "opt/inline_plan.h"
#include "opt/table.h"

namespace opt {
namespace {

TEST_CASE("a leaf function gets no inline decision") {
  ir::StorageBuilder builder;
  const ir::TypeIdx i32 = builder.primitive(ir::TypeTag::I32);
  const ir::ImmutableIdx zero =
      builder.immutable({.type = i32, .data = {.i32_value = 0}});
  ir::OperandSeq args;
  args.push(builder.operand(ir::Operand::from_immutable(zero, i32)));
  const ir::InstructionIdx ret = builder.instr({
      .op = ir::Opcode::Ret,
      .flags = {},
      .dst = ir::RegisterIdx(base::INVALID_IDX),
      .measure = ir::TypeIdx::invalid(),
      .operands = args.finish(),
  });
  ir::InstrSeq instrs;
  instrs.push(ret);
  const ir::BlockIdx block =
      builder.block({.instrs = instrs.finish(), .block_params = {}});
  builder.function({
      .meta = {.return_type = i32,
               .param_types = {},
               .name = str::EMPTY_STRING_ID,
               .path = str::EMPTY_STRING_ID,
               .kind = ir::SymbolKind::Free,
               .generics = ir::TypeIdxRange{}},
      .blocks = {block, 1},
  });
  const ir::VerifiedStorage storage = std::move(builder).build().unwrap();
  OptimizationTable table;
  analyze_inline_plan(*storage, table);
  for (ir::FunctionIdx fn : storage->functions().idx_range()) {
    CHECK(table.inline_decision(fn) == nullptr);
  }
}

TEST_CASE("an inline fact answers by function") {
  OptimizationTable table;
  const ir::FunctionIdx fn(7);
  CHECK(table.inline_decision(fn) == nullptr);
  table.add_inline({fn, InlineDecision::Never});
  const InlineDecision* decision = table.inline_decision(fn);
  CHECK(decision != nullptr);
  if (decision != nullptr) {
    CHECK(*decision == InlineDecision::Never);
  }
  CHECK(table.inline_decision(ir::FunctionIdx(8)) == nullptr);
}

}  // namespace
}  // namespace opt
