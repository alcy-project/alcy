// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <span>
#include <vector>

#include "codegen/object/dwarf.h"
#include "fpag/str/string_pool_id.h"
#include "ir/function.h"
#include "ir/storage.h"
#include "ir/symbol_table.h"
#include "ir/type.h"

namespace codegen::direct {

// The debug type records for a whole storage, indexed like its
// types: record `i` describes IR type `i`, with synthetic records
// (fat-pointer rows, the unspecified type) appended after. Sizes
// and field offsets follow the layout the direct backends emit.
[[nodiscard]] std::vector<object::DebugType> build_debug_types(
    const ir::Storage& storage,
    const ir::SymbolTable& strings,
    std::span<const std::span<const str::StringPoolId>> struct_field_names,
    ir::PointerWidth width);

// The subroutine record for one function's signature, to append to
// the records above: return type first, then the parameters.
[[nodiscard]] object::DebugType build_debug_subroutine(
    const ir::FunctionMeta& meta);

}  // namespace codegen::direct
