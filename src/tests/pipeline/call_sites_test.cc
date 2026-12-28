// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pipeline/call_sites.h"

#include <span>
#include <string_view>
#include <vector>

#include "codegen/backend.h"
#include "diag/span.h"
#include "doctest/doctest.h"
#include "fpag/base/numeric.h"
#include "fpag/str/string_pool_id.h"
#include "i18n/language.h"
#include "ir/common.h"
#include "ir/storage.h"
#include "pipeline/pipeline_context.h"
#include "source/source.h"
#include "tests/lowering/lowering_fixture.h"

namespace pipeline {

TEST_CASE("Call sites render the instruction spans") {
  PipelineContext ctx{i18n::Language::EnUs};
  const source::FileId main =
      ctx.sources.add_virtual("main.al", "fn main() {\n  panic(\"x\")\n}\n");
  const std::vector<diag::Span> spans{
      diag::Span{.file = main, .offset = 14, .length = 5},
      diag::Span{.file = source::UNKNOWN_FILE, .offset = 0, .length = 0},
      diag::Span{.file = 9999, .offset = 0, .length = 0},
  };
  const std::vector<str::StringPoolId> sites = render_instr_sites(ctx, spans);
  CHECK(sites.size() == 3);
  if (sites.size() != 3) {
    return;
  }
  CHECK(ctx.strings.get(sites[0]) == "main.al:2:3");
  CHECK(sites[1] == str::EMPTY_STRING_ID);
  CHECK(sites[2] == str::EMPTY_STRING_ID);
  CHECK(!ctx.bag.has_errors());
}

TEST_CASE("Debug locations render positions and variables") {
  lowering::Fixture f;
  lowering::VirtualDir dir;
  lowering::write_all(dir, {{"main.al",
                             "fn add(a: i32, b: i32) -> i32 {\n"
                             "  x := a + b\n"
                             "  ret x\n"
                             "}\n"
                             "fn main() -> i32 { ret add(40, 2) }\n"}});
  const lowering::LowerCase result =
      lowering::lower_case(dir, "main.al", {"main.al"}, f);
  CHECK(result.ok);
  CHECK(result.lowered.has_value());
  if (!result.ok || !result.lowered.has_value()) {
    return;
  }
  const DebugLocations locations =
      render_debug_locations(f.ctx, *result.lowered);
  const ir::Storage& storage = *result.lowered->storage;
  CHECK(locations.instr.size() == storage.instrs().size());
  CHECK(locations.funcs.size() == storage.functions().size());
  CHECK(!locations.files.empty());
  if (locations.files.empty()) {
    return;
  }
  CHECK(f.ctx.strings.get(locations.files[0]) == "main.al");
  bool saw_position = false;
  for (const codegen::SourceLocation& at : locations.instr) {
    saw_position = saw_position || at.file != codegen::SourceLocation::NO_FILE;
  }
  CHECK(saw_position);
  bool saw_local = false;
  bool saw_param = false;
  for (const codegen::DebugVariable& var : locations.vars) {
    CHECK(var.decl.file != codegen::SourceLocation::NO_FILE);
    if (f.ctx.strings.get(var.name) == "x") {
      saw_local = var.decl.line == 2 && !var.is_param;
    }
    if (f.ctx.strings.get(var.name) == "a") {
      saw_param = var.is_param;
    }
  }
  CHECK(saw_local);
  CHECK(saw_param);
  bool saw_decl = false;
  for (const ir::FunctionIdx idx : storage.functions().idx_range()) {
    if (f.strings.get(storage.functions()[idx].meta.name) != "add") {
      continue;
    }
    saw_decl = locations.funcs[idx.idx].line == 1;
  }
  CHECK(saw_decl);
  CHECK(!f.bag.has_errors());
}

}  // namespace pipeline
