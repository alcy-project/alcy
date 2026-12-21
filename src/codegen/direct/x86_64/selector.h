// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <string>

#include "codegen/backend.h"
#include "codegen/direct/selector_base.h"
#include "codegen/direct/x86_64/minst.h"
#include "ir/common.h"

namespace codegen::direct::x86_64 {

using SelectContext = direct::SelectContext;

// The symbol one function's definition carries inside the object it is
// part of. The entry is named by the wrapper the backend writes; every
// other body is this object's own, and the name only has to be stable
// within the one object a call reaches it from.
[[nodiscard]] std::string internal_symbol(ir::FunctionIdx index);

[[nodiscard]] base::Result<Body, codegen::EmitError> select_function(
    const SelectContext& context);

}  // namespace codegen::direct::x86_64
