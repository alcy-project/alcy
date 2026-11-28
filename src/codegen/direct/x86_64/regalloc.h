// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <optional>
#include <unordered_map>
#include <vector>

#include "codegen/direct/x86_64/isa.h"
#include "ir/common.h"
#include "ir/storage.h"
#include "ir/type.h"

namespace codegen::direct::x86_64 {

[[nodiscard]] std::vector<std::optional<Reg>> allocate_ssa_registers(
    const ir::Storage& storage,
    ir::FunctionIdx function,
    const std::unordered_map<u32, u32>& vreg_of_register,
    u32 vreg_count,
    ir::PointerWidth width);

}  // namespace codegen::direct::x86_64
