// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <string_view>

#include "codegen/direct/aarch64/minst.h"
#include "codegen/direct/aarch64/rodata.h"
#include "codegen/direct/runtime_registry.h"

namespace codegen::direct::aarch64::runtime {

// Whether this runtime has a body for the named external function: a
// runtime symbol decodes to the item its kind spells, and a plain name
// matches only itself.
[[nodiscard]] bool defines(std::string_view name);

// The body for one name. The caller checks `defines` first.
[[nodiscard]] Body build(std::string_view name,
                         RoData& rodata,
                         const RuntimeOptions& options = {});

}  // namespace codegen::direct::aarch64::runtime
