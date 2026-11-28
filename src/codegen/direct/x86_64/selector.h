// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <span>
#include <string>

#include "codegen/backend.h"
#include "codegen/direct/x86_64/minst.h"
#include "codegen/direct/x86_64/rodata.h"
#include "diag/bag.h"
#include "diag/span.h"
#include "fpag/base/result.h"
#include "fpag/str/string_pool_id.h"
#include "ir/common.h"
#include "ir/function.h"
#include "ir/storage.h"
#include "ir/symbol_table.h"
#include "ir/type.h"
#include "overlay/overlay.h"

namespace codegen::direct::x86_64 {

// The symbol one function's definition carries inside the object it is
// part of. The entry is named by the wrapper the backend writes; every
// other body is this object's own, and the name only has to be stable
// within the one object a call reaches it from.
[[nodiscard]] std::string internal_symbol(ir::FunctionIdx index);

// Selects one function's body: verified IR in, machine instructions out,
// with a virtual register for every IR register the body reads. The
// three-address shapes the IR already carries are kept, so allocation is
// the only stage that knows what a register costs.
//
// A construct the selector has no lowering for is reported at the place
// it was written, and the failure names it rather than guessing.
// What selecting one function reads. The bundle travels unchanged into
// the selector, so a caller adds a setting in one place rather than at
// both ends of a ten-argument hand-off.
struct SelectContext {
  const ir::Storage& storage;
  const ir::SymbolTable& strings;
  std::span<const diag::Span> spans;
  const ir::Function& function;
  diag::DiagBag& bag;
  ir::PointerWidth width;
  RoData& rodata;
  const overlay::Overlay* overlay = nullptr;
  std::span<const str::StringPoolId> site_names;
  bool backtrace = false;
};

[[nodiscard]] base::Result<Body, codegen::EmitError> select_function(
    const SelectContext& context);

}  // namespace codegen::direct::x86_64
