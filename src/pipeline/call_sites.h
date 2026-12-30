// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <span>
#include <vector>

#include "codegen/backend.h"
#include "diag/span.h"
#include "fpag/str/string_pool_id.h"
#include "lowering/lowering.h"
#include "pipeline/pipeline_context.h"

namespace pipeline {

// Rendered `file:line:column` spellings parallel to `spans`, interned in
// the context's string table for a backend that names call sites. A span
// that names no known file renders as the empty name, which a backtrace
// prints as no site at all. Built only for a backtrace emission: every
// other build leaves the table - and the interning - out.
std::vector<str::StringPoolId> render_instr_sites(
    PipelineContext& ctx,
    std::span<const diag::Span> spans);

// The structured debug locations one emission carries: the file
// spellings, one position per instruction and per function, and
// every named local attributed to the function defining its
// register. Rendered only for a debug-information emission, the
// way `render_instr_sites` renders only for a backtrace one.
struct DebugLocations {
  std::vector<str::StringPoolId> files;
  std::vector<codegen::SourceLocation> instr;
  std::vector<codegen::SourceLocation> funcs;
  std::vector<codegen::DebugVariable> vars;
  // The lexical scopes the bindings live in, and per instruction the
  // innermost scope its span sits in (`NO_SCOPE` for the function
  // scope), which is what a block DIE's range is built from.
  std::vector<codegen::DebugScope> scopes;
  std::vector<u32> instr_scopes;
  // Parallel to the storage's struct types, and the spans over them
  // the request carries.
  std::vector<std::vector<str::StringPoolId>> struct_fields;
  std::vector<std::span<const str::StringPoolId>> struct_field_spans;
};

DebugLocations render_debug_locations(PipelineContext& ctx,
                                      const lowering::LoweredPackage& package);

}  // namespace pipeline
