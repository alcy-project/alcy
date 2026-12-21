// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include "codegen/direct/aarch64/frame.h"
#include "codegen/direct/aarch64/minst.h"

namespace codegen::direct::aarch64 {

void allocate(Body& body, const Frame& frame);

}  // namespace codegen::direct::aarch64
