// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <string_view>

#include "fpag/base/numeric.h"

namespace text {

struct Utf8Scalar {
  u32 value = 0;
  u8 length = 1;
  bool valid = false;
};

// Decodes one scalar without consulting the locale. Invalid input consumes one
// byte so hostile source text always makes progress.
Utf8Scalar decode_utf8(std::string_view bytes, usize offset);

// One-based source columns count Unicode scalar values and tabs as one. An
// invalid byte counts as one scalar to preserve that invariant.
u32 scalar_column(std::string_view bytes,
                  usize begin,
                  usize end,
                  u32 initial_column = 1);

// Terminal cells, unlike source columns, account for combining and wide
// characters. Tabs advance to the next stop of `tab_width`.
u32 display_column(std::string_view bytes,
                   usize begin,
                   usize end,
                   u32 initial_column = 1,
                   u32 tab_width = 4);

// Number of terminal cells a scalar occupies under the renderer's fixed,
// locale-independent Unicode ranges.
u32 scalar_display_width(u32 scalar);

}  // namespace text
