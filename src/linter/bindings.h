// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <string_view>
#include <vector>

#include "diag/span.h"
#include "fpag/base/numeric.h"
#include "linter/context.h"

namespace linter {

// One name a function or closure declares, and what the body does with
// it. Reads count every mention of the name anywhere in its scope;
// mutations count reassignments, mutable borrows, and method-call
// receivers, which is deliberately conservative: a method may take its
// receiver newly exclusively, and counting every receiver as a mutation
// keeps the unused-mut rule from flagging a binding that is only ever
// written through a method.
struct BindingUse {
  std::string_view name;
  // The identifier as written, which is where a finding points.
  diag::Span span;
  // Whether the declaration spelled mut.
  bool is_mut = false;
  // Whether the binding is a parameter rather than a let: the two are
  // reported with different wording.
  bool is_param = false;
  u32 reads = 0;
  u32 mutations = 0;
  // The bound name never used: a binding the desugarer freshened because
  // it shadows one in an enclosing scope. The unused and mut rules do not
  // need it; the shadow rule reads it.
  bool is_shadowed = false;
  // Whether the binding is a block-scoped use rather than a let: the
  // unused-variable rule leaves it to unused-import, which reports it
  // against the statement this span names.
  bool is_import = false;
  diag::Span statement{};
};

// The bindings one module declares, in the order their scopes closed.
// Built once per module and read by every rule that asks for it, so the
// three rules over a name walk the syntax once between them rather than
// once each.
struct BindingIndex {
  std::vector<BindingUse> bindings;
};

// Collects every binding the module's own items declare, clearing the
// index first. An item that declares no body (a struct, a use) adds
// nothing; closures nested in a function add their own bindings, so one
// call covers the module.
void collect_bindings(LintContext& ctx, BindingIndex& index);

}  // namespace linter
