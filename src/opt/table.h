// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <vector>

#include "ir/storage.h"

namespace opt {

// The optimizer's decision about inlining one function. A backend that
// has an inliner translates the decision into its own attribute; a
// backend without one ignores it. An explicit source-level hint is not
// overridden by an advisory fact.
enum class InlineDecision : u8 { Always, Never };

struct InlineFact {
  ir::FunctionIdx function;
  InlineDecision decision;
};

class OptimizationTable {
 public:
  const InlineDecision* inline_decision(ir::FunctionIdx fn) const {
    for (const InlineFact& fact : inline_plan_) {
      if (fact.function == fn) {
        return &fact.decision;
      }
    }
    return nullptr;
  }

  void add_inline(InlineFact fact) { inline_plan_.push_back(fact); }

 private:
  std::vector<InlineFact> inline_plan_;
};

}  // namespace opt
