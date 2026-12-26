// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "ast/primitives.h"

#include <array>
#include <optional>
#include <string_view>

#include "ast/ast.h"

namespace ast {

namespace {

struct Spelling {
  std::string_view text;
  PrimitiveKind kind;
};

constexpr std::array<Spelling, 18> SPELLINGS = {{
    {"i8", PrimitiveKind::I8},
    {"i16", PrimitiveKind::I16},
    {"i32", PrimitiveKind::I32},
    {"i64", PrimitiveKind::I64},
    {"i128", PrimitiveKind::I128},
    {"isize", PrimitiveKind::Isize},
    {"u8", PrimitiveKind::U8},
    {"u16", PrimitiveKind::U16},
    {"u32", PrimitiveKind::U32},
    {"u64", PrimitiveKind::U64},
    {"u128", PrimitiveKind::U128},
    {"usize", PrimitiveKind::Usize},
    {"f32", PrimitiveKind::F32},
    {"f64", PrimitiveKind::F64},
    {"bool", PrimitiveKind::Bool},
    {"str", PrimitiveKind::Str},
    {"char", PrimitiveKind::Char},
    {"rune", PrimitiveKind::Rune},
}};

}  // namespace

std::optional<PrimitiveKind> primitive_by_spelling(std::string_view spelling) {
  // Eighteen short names, linearly probed. The length bound is the
  // probe's real work: an identifier like `println` pays one compare
  // where the table would pay eighteen.
  if (spelling.size() < 2 || spelling.size() > 5) {
    return std::nullopt;
  }
  for (const Spelling& entry : SPELLINGS) {
    if (entry.text.size() != spelling.size()) {
      continue;
    }
    if (entry.text == spelling) {
      return entry.kind;
    }
  }
  return std::nullopt;
}

bool is_primitive_spelling(std::string_view spelling) {
  return primitive_by_spelling(spelling).has_value();
}

std::string_view spelling_of(PrimitiveKind kind) {
  for (const Spelling& entry : SPELLINGS) {
    if (entry.kind == kind) {
      return entry.text;
    }
  }
  return {};
}

}  // namespace ast
