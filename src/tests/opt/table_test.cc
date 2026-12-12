// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "opt/table.h"

#include <utility>

#include "doctest/doctest.h"
#include "ir/common.h"
#include "ir/storage.h"
#include "ir/storage_builder.h"
#include "opt/analyzer.h"

namespace opt {
namespace {

TEST_CASE("an empty table reports no inline decision") {
  const OptimizationTable table;
  CHECK(table.inline_decision(ir::FunctionIdx(0)) == nullptr);
}

TEST_CASE("analyze of an empty storage records no inline decision") {
  ir::StorageBuilder builder;
  const ir::VerifiedStorage storage = std::move(builder).build().unwrap();
  const OptimizationTable table = analyze(*storage);
  CHECK(table.inline_decision(ir::FunctionIdx(0)) == nullptr);
}

}  // namespace
}  // namespace opt
