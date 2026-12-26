// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <optional>
#include <string_view>

#include "ast/ast.h"

namespace ast {

// The primitive type spellings, in the canonical order the language
// names them. They are identifiers the lexer reads as any other name:
// what makes one a type is the position that reads it. The parser maps
// a spelling in type position to the `PrimitiveKind` this table names,
// and every other reader - the analyzer's nominal registration, the
// language server's classification, the tests that pin the set - asks
// the same table rather than keeping a list of its own.
std::optional<PrimitiveKind> primitive_by_spelling(std::string_view spelling);

// Whether the spelling names a primitive type.
bool is_primitive_spelling(std::string_view spelling);

// The spelling of a primitive kind, for diagnostics and tests.
std::string_view spelling_of(PrimitiveKind kind);

}  // namespace ast
