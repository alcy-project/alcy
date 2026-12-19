// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pkg/toml_span.h"

#include <string_view>

#include "diag/span.h"
#include "doctest/doctest.h"
#include "toml++/impl/source_region.hpp"

namespace pkg {

namespace {

// Names a region the way toml++ hands one over, and answers the span
// through the cache under test.
diag::Span span_of(const TomlSpanCache& cache,
                   u32 line,
                   u32 begin_column,
                   u32 end_column) {
  toml::source_region region;
  region.begin.line = line;
  region.begin.column = begin_column;
  region.end.line = line;
  region.end.column = end_column;
  return cache.span(region);
}

u32 line_offset(std::string_view bytes, u32 line) {
  u32 offset = 0;
  for (u32 current = 1; current < line && offset < bytes.size(); ++offset) {
    if (bytes[offset] == '\n' ||
        (bytes[offset] == '\r' &&
         (offset + 1 == bytes.size() || bytes[offset + 1] != '\n'))) {
      ++current;
    }
  }
  return offset;
}

}  // namespace

TEST_CASE("Span cache answers LF, CRLF, and CR lines at the same offsets") {
  constexpr std::string_view LF = "[package]\nname = \"app\"\n";
  constexpr std::string_view CRLF = "[package]\r\nname = \"app\"\r\n";
  constexpr std::string_view CR = "[package]\rname = \"app\"\r";
  for (const std::string_view* bytes : {&LF, &CRLF, &CR}) {
    TomlSpanCache cache{*bytes, 3};
    // The value `name` sits on line 2, column 1 (its quotes) through
    // column 11 (one past the closing quote).
    const diag::Span span = span_of(cache, 2, 1, 11);
    const u32 base = line_offset(*bytes, 2);
    CHECK(span.file == 3);
    CHECK(span.offset == base);
    CHECK(span.length == 10);
  }
}

TEST_CASE("Span cache continues a walk and rewalks a line backward") {
  constexpr std::string_view BYTES = "a = 1\nb = { x = 1, y = 2 }\n";
  TomlSpanCache cache{BYTES, 5};
  // Forward on line 2: the second question continues from the first.
  // Columns 10 through 15 spell ` 1, y `.
  const diag::Span later = span_of(cache, 2, 10, 16);
  const u32 base = line_offset(BYTES, 2);
  CHECK(later.offset == base + 9);
  CHECK(later.length == 6);
  // Backward on the same line: the memo misses and the walk restarts
  // at the line's first byte.
  const diag::Span earlier = span_of(cache, 2, 1, 8);
  CHECK(earlier.offset == base);
  CHECK(earlier.length == 7);
  // Forward again: the memo holds the earlier question now.
  // Columns 17 through 20 spell `= 2 }`.
  const diag::Span again = span_of(cache, 2, 17, 21);
  CHECK(again.offset == base + 16);
  CHECK(again.length == 4);
}

TEST_CASE("Span cache clamps a column past its line and a line past the file") {
  constexpr std::string_view BYTES = "a = 1\nb = 2";
  TomlSpanCache cache{BYTES, 7};
  // Column 100 clamps to the line's end (the terminator byte offset).
  const diag::Span over = span_of(cache, 1, 3, 100);
  CHECK(over.offset == 2);
  CHECK(over.length == 3);
  // A line past the document answers the document's end.
  const diag::Span past = span_of(cache, 40, 1, 5);
  CHECK(past.offset == BYTES.size());
  CHECK(past.length == 0);
}

}  // namespace pkg
