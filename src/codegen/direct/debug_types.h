// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <span>
#include <unordered_map>
#include <vector>

#include "codegen/backend.h"
#include "codegen/object/dwarf.h"
#include "fpag/str/string_pool_id.h"
#include "ir/common.h"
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

// One function's lexical scopes, ready for the encoder: a block per
// package scope the function opened, its range the rise of the
// instructions attributed to it, and the package-index-to-block map
// a variable's scope reads.
struct ScopeLayout {
  std::vector<object::DebugBlockInfo> blocks;
  std::unordered_map<u32, u32> local;
};

// `srcs` and `offsets` run in step over the body's machine
// instructions: the IR instruction each came from (`NO_SRC` for
// none) and the text offset it was placed at, rising.
[[nodiscard]] ScopeLayout build_debug_scopes(
    std::span<const u32> srcs,
    std::span<const u64> offsets,
    u64 function_size,
    ir::FunctionIdx function,
    std::span<const codegen::DebugScope> scopes,
    std::span<const u32> instr_scopes);

}  // namespace codegen::direct
