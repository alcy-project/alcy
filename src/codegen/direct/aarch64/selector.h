// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include "codegen/backend.h"
#include "codegen/direct/aarch64/minst.h"
#include "codegen/direct/selector_base.h"

namespace codegen::direct::aarch64 {

using SelectContext = direct::SelectContext;

[[nodiscard]] base::Result<Body, codegen::EmitError> select_function(
    const SelectContext& context);

}  // namespace codegen::direct::aarch64
