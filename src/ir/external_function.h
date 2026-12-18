// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include "fpag/base/numeric.h"
#include "ir/function.h"
#include "ir/type.h"

namespace ir {

struct ExternalFunction {
  FunctionMeta meta;

  CallingConvention calling_conv;
};

}  // namespace ir
