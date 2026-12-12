// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include "ir/storage.h"
#include "opt/table.h"

namespace opt {

// Decides which functions a backend should keep out of line. The rule
// is about IR shape, not about any language's inliner: a large function
// with nested loops that is called from several places multiplies its
// inner loop at each call site once inlined. Backends with an inliner
// translate the decision to an attribute; backends without one ignore it.
void analyze_inline_plan(const ir::Storage& storage, OptimizationTable& table);

}  // namespace opt
