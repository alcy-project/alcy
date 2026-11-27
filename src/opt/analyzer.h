// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include "fpag/debug/profiler/profiler.h"
#include "ir/storage.h"
#include "opt/options.h"
#include "opt/table.h"

namespace opt {

// Computes advisory facts from the final IR. No table is built when the
// optimize profile is off.
OptimizationTable analyze(const ir::Storage& storage,
                          const OptimizationOptions& options,
                          debug::Profiler* profiler = nullptr);

}  // namespace opt
