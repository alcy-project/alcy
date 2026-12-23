// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <array>
#include <string>
#include <string_view>

#include "fpag/base/numeric.h"

namespace unicode {

// One invalid byte sequence the validator found.
struct InvalidUtf8 {
  usize offset;  // Byte offset of the lead byte of the broken sequence.
  usize length;  // Length of the broken sequence, at least 1.
};

// The result of scanning a buffer for well-formedness. `spots` holds
// the first few offenders so a diagnostic can point at them; `total`
// counts them all.
struct Utf8Report {
  static constexpr usize MAX_SPOTS = 8;
  usize total = 0;
  std::array<InvalidUtf8, MAX_SPOTS> spots{};

  usize reported() const { return total < MAX_SPOTS ? total : MAX_SPOTS; }
};

// Scans `bytes` for ill-formed sequences. A sequence is one the UTF-8
// well-formedness rules reject: a stray continuation, a lead the
// alphabet does not grant, an overlong form, a surrogate, or one past
// U+10FFFF. Always terminates; O(n).
Utf8Report validate_utf8(std::string_view bytes);

// Whether `bytes` is well-formed UTF-8.
bool is_well_formed(std::string_view bytes);

struct Scalar {
  u32 value;
  usize length;
};

// Decodes the scalar at `at`. Returns false when the bytes at `at` do
// not form one (the caller's buffer is then not well-formed).
bool decode_scalar(std::string_view bytes, usize at, Scalar* out);

// UAX #31 identifier properties of Unicode 18.0.0, restricted the way
// the language uses them: U+200C and U+200D are not identifier
// characters. `is_xid_start` does not include U+005F; the identifier
// rule (leading `_`) lives in the lexer.
bool is_xid_start(u32 scalar);
bool is_xid_continue(u32 scalar);

// Normalizes well-formed UTF-8 to Normalization Form C (UAX #15).
std::string nfc(std::string_view utf8);

}  // namespace unicode
