// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <string>
#include <string_view>

#include "fmt/format.h"
#include "fpag/base/numeric.h"

namespace diag {

// Consumes the catalog's inline markup - `code`, **strong**, *em*, and
// a link's label - into terminal-styled text appended to `out`. Code
// spans take cyan, strong bold, emphasis italic; a link keeps its
// label and drops its destination, which is where a URL has no place
// to sit. With `color` off the markup is consumed without styling, so
// plain output carries no marker characters. Unmatched markers read as
// literal text.
void append_markup(fmt::memory_buffer& out,
                   bool color,
                   std::string_view message);

// The same consumption into one owned string, with `visible` set to
// the column count the text occupies with the styles excluded - the
// width a wrapper measures and the number a column layout pads by.
std::string consume_markup(std::string_view message,
                           bool color,
                           usize& visible);

// The columns `text` occupies, ANSI style sequences excluded: the
// width a layout of styled fragments measures by.
usize visible_width(std::string_view text);

}  // namespace diag
