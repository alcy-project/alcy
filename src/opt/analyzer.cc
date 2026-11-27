// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "opt/analyzer.h"

#include "fpag/debug/profiler/profile_scope.h"
#include "ir/storage.h"
#include "opt/features.h"
#include "opt/inline_plan.h"
#include "opt/options.h"
#include "opt/table.h"

namespace opt {

OptimizationTable analyze(const ir::Storage& storage,
                          const OptimizationOptions& options,
                          debug::Profiler* profiler) {
  OptimizationTable table;
  if (options[Feature::inline_plan]) {
    PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(profiler, "inline-plan", "opt");
    analyze_inline_plan(storage, table);
  }
  return table;
}

}  // namespace opt
