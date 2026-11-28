// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include "codegen/direct/riscv64/frame.h"
#include "codegen/direct/riscv64/minst.h"

namespace codegen::direct::riscv64 {

void allocate(Body& body, const Frame& frame);

}  // namespace codegen::direct::riscv64
