// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "opt/table.h"

#include <utility>

#include "doctest/doctest.h"
#include "fpag/str/string_pool_id.h"
#include "ir/common.h"
#include "ir/function.h"
#include "ir/opcode.h"
#include "ir/operand.h"
#include "ir/seq_builder.h"
#include "ir/storage.h"
#include "ir/storage_builder.h"
#include "ir/type.h"
#include "opt/analyzer.h"
#include "opt/options.h"

namespace opt {
namespace {

ir::VerifiedStorage one_function() {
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
  return std::move(builder).build().unwrap();
}

TEST_CASE("an empty table reports no inline decision") {
  const OptimizationTable table;
  CHECK(table.inline_decision(ir::FunctionIdx(0)) == nullptr);
}

TEST_CASE("an empty storage opts out of every fact") {
  ir::StorageBuilder builder;
  const ir::VerifiedStorage storage = std::move(builder).build().unwrap();
  const OptimizationTable table = analyze(*storage, opt::default_options(true));
  CHECK(table.inline_decision(ir::FunctionIdx(0)) == nullptr);
}

TEST_CASE("analyze decides the release facts from the storage") {
  const ir::VerifiedStorage storage = one_function();
  const OptimizationTable table = analyze(*storage, opt::default_options(true));
  CHECK(table.inline_decision(ir::FunctionIdx(0)) == nullptr);
}

}  // namespace
}  // namespace opt
