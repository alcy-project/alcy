// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "fpag/base/numeric.h"
#include "ir/type.h"
#include "ir/type_util.h"
#include "text/unescape.h"

namespace analyzer {

// Shared format-string support for `fmt::write` checking (analyzer)
// and expansion (lowering, which reuses these over evaluated bytes).
// Decoding MUST match the runtime literal rules byte for byte.

// A placeholder without a `{:.N}` precision.
inline constexpr u8 FMT_NO_PRECISION = 0xFF;
// The largest accepted precision. The expansion's scratch buffers are
// compile-time constants sized from it.
inline constexpr u8 FMT_MAX_PRECISION = 17;

// The compiler-expanded items, named once for the checker and lowering.
// Staged-package membership is checked at each use; the names alone
// never decide recognition.
inline constexpr std::string_view FMT_EXPANDED_NAMES[] = {"write", "format"};
inline constexpr std::string_view IO_EXPANDED_NAMES[] = {"print", "println",
                                                         "eprint", "eprintln"};

template <usize N>
bool is_expanded_name(std::string_view name,
                      const std::string_view (&names)[N]) {
  for (std::string_view candidate : names) {
    if (candidate == name) {
      return true;
    }
  }
  return false;
}

struct FmtPiece {
  bool is_arg = false;
  std::string literal;
  u32 arg = 0;
  // Fractional digits for a float argument, from `{:.N}`; the default
  // when the placeholder names none.
  u8 precision = FMT_NO_PRECISION;
  // Whether the piece spelled the `f` conversion (`{:.Nf}`). The two
  // spellings are one piece, and the lint asks for the explicit one.
  bool explicit_float = false;
};

enum class FmtError : u8 {
  None,
  UnclosedBrace,
  UnmatchedBrace,
  Specifier,
};

// Decodes string-literal escapes exactly like lowering, which shares
// the implementation so the two cannot drift.
inline std::string unescape_format_string(std::string_view spelling) {
  return text::unescape_string(spelling);
}

struct FmtTemplate {
  std::vector<FmtPiece> pieces;
  u32 placeholders = 0;
  FmtError error = FmtError::None;
  usize error_pos = 0;
};

// Splits decoded bytes into literal pieces and sequential `{}`
// placeholders. `{{`/`}}` escape; anything else in braces errors.
FmtTemplate parse_format_string(const std::string& bytes);

// Closed convertible set: integers, bools, strings, and floats.
inline bool is_formattable_tag(ir::TypeTag tag) {
  return tag == ir::TypeTag::I1 || tag == ir::TypeTag::Str ||
         tag == ir::TypeTag::F32 || tag == ir::TypeTag::F64 ||
         (ir::is_integer_type(tag) && tag != ir::TypeTag::I1);
}

// A `{:.N}` precision applies to floats only: no other convertible
// type has fractional digits to fill.
inline bool fmt_piece_matches_argument(const FmtPiece& piece, ir::TypeTag tag) {
  if (piece.precision == FMT_NO_PRECISION) {
    return true;
  }
  return tag == ir::TypeTag::F32 || tag == ir::TypeTag::F64;
}

}  // namespace analyzer
