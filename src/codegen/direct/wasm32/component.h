// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <vector>

#include "fpag/base/numeric.h"

namespace codegen::direct::wasm32 {

// Wraps a wasip2 core module in the component that hosts it: the
// `wasi:cli`/`wasi:io` imports the runtime meets are lowered beside the
// module's own memory, and the `wasi:cli/run` export the host starts is
// lifted from the module's entry. The module must export its memory,
// `cabi_realloc`, and its entry, and import the wasi interfaces the
// runtime declares.
std::vector<u8> wrap_component(std::vector<u8> core);

}  // namespace codegen::direct::wasm32
