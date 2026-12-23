// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Adversarial spans through the diagnostic renderer.
//
// The renderer takes a byte offset and a length into a source buffer and
// turns them into a `line:col` and a caret run. Every field is
// attacker-influenced: a diagnostic comes from wherever an error was
// detected, and the span arithmetic is where the column bug lived, where
// byte columns put a caret after every multi-byte character.
//
// The property is self-consistency of the output: the column the header
// reports must be the column the caret line actually starts at, and both
// must stay inside the line. That is checkable by parsing the renderer's
// own output, so it needs no knowledge of the correct answer.

#include <optional>
#include <string_view>

#include "diag/bag.h"
#include "diag/diagnostic.h"
#include "diag/render.h"
#include "diag/span.h"
#include "diag/stage.h"
#include "fmt/format.h"
#include "fpag/base/numeric.h"
#include "fpag/mem/arena.h"
#include "i18n/language.h"

namespace {

// The buffer every span is measured against, and the fetch the renderer
// is handed. Fixed rather than derived from the input so a failure names
// one span shape instead of an input shape.
constexpr std::string_view SOURCE =
    "fn main() {\n"
    "  s := \"\xe6\x97\xa5\xe6\x9c\xac\" + tab;\n"
    "  x := @\n"
    "}\n"
    "\tindented\n";

std::optional<diag::SourceText> fetch(u32 file, const void*) {
  if (file == 1) {
    return diag::SourceText{"main.al", SOURCE};
  }
  return std::nullopt;
}

// Where a byte offset sits in SOURCE, counted the two ways the renderer
// reports positions: the header names a line and a Unicode scalar
// column (a tab counts one), and the caret is drawn at a terminal cell
// column (wide characters take two, combining marks none, a tab
// advances to the next stop of four). The contract is
// docs/tools/diagnostics.md, and the two columns differ exactly where
// the fixture carries text a byte column would misplace.
struct Located {
  u32 line = 1;
  u32 scalar = 1;
  u32 cells = 1;
};

// The cells one scalar occupies, matching the renderer's own table for
// every character the fixture can carry.
u32 cell_width(const u32 scalar) {
  if (scalar == 0x200D || (scalar >= 0x0300 && scalar <= 0x036F)) {
    return 0;
  }
  if ((scalar >= 0x1100 && scalar <= 0x115F) || scalar == 0x2329 ||
      scalar == 0x232A || (scalar >= 0x2E80 && scalar <= 0x303E) ||
      (scalar >= 0x3041 && scalar <= 0x33FF) ||
      (scalar >= 0x3400 && scalar <= 0x4DBF) ||
      (scalar >= 0x4E00 && scalar <= 0x9FFF) ||
      (scalar >= 0xA000 && scalar <= 0xA4CF) ||
      (scalar >= 0xAC00 && scalar <= 0xD7A3) ||
      (scalar >= 0xF900 && scalar <= 0xFAFF) ||
      (scalar >= 0xFE30 && scalar <= 0xFE4F) ||
      (scalar >= 0xFF00 && scalar <= 0xFF60) ||
      (scalar >= 0x20000 && scalar <= 0x2FFFD) ||
      (scalar >= 0x30000 && scalar <= 0x3FFFD)) {
    return 2;
  }
  return 1;
}

Located locate(const std::string_view bytes, const u32 offset) {
  Located at_line;
  const usize stop = offset < bytes.size() ? offset : bytes.size();
  usize at = 0;
  while (at < stop) {
    const u8 byte = static_cast<u8>(bytes[at]);
    if (byte == '\n') {
      ++at_line.line;
      at_line.scalar = 1;
      at_line.cells = 1;
      ++at;
      continue;
    }
    if (byte == '\t') {
      at_line.scalar += 1;
      at_line.cells = ((at_line.cells - 1) / 4 + 1) * 4 + 1;
      ++at;
      continue;
    }
    u32 scalar = 0;
    usize length = 1;
    if ((byte & 0x80) == 0) {
      scalar = byte;
    } else if ((byte & 0xE0) == 0xC0) {
      scalar = byte & 0x1F;
      length = 2;
    } else if ((byte & 0xF0) == 0xE0) {
      scalar = byte & 0x0F;
      length = 3;
    } else if ((byte & 0xF8) == 0xF0) {
      scalar = byte & 0x07;
      length = 4;
    } else {
      // An invalid byte is one scalar the way the renderer's decoder
      // treats it, so a span that starts mid-sequence counts the same.
      at_line.scalar += 1;
      at_line.cells += 1;
      at += 1;
      continue;
    }
    for (usize i = 1; i < length && at + i < bytes.size(); ++i) {
      scalar = (scalar << 6) | (static_cast<u8>(bytes[at + i]) & 0x3F);
    }
    at_line.scalar += 1;
    at_line.cells += cell_width(scalar);
    at += length;
  }
  return at_line;
}

// The line and scalar column the " --> file:line:col" header claims.
std::optional<Located> parse_header(const std::string_view line) {
  const usize arrow = line.find("-->");
  if (arrow == std::string_view::npos) {
    return std::nullopt;
  }
  const std::string_view rest = line.substr(arrow + 3);
  const usize second = rest.rfind(':');
  if (second == std::string_view::npos || second == 0) {
    return std::nullopt;
  }
  const usize first = rest.rfind(':', second - 1);
  if (first == std::string_view::npos) {
    return std::nullopt;
  }
  u32 values[2] = {0, 0};
  const usize ends[2] = {second, rest.size()};
  for (usize which = 0; which < 2; ++which) {
    bool any = false;
    for (usize i = (which == 0 ? first + 1 : second + 1); i < ends[which];
         ++i) {
      if (rest[i] < '0' || rest[i] > '9') {
        return std::nullopt;
      }
      values[which] = values[which] * 10 + static_cast<u32>(rest[i] - '0');
      any = true;
    }
    if (!any) {
      return std::nullopt;
    }
  }
  return Located{values[0], values[1], 0};
}

// The cell column the caret line starts at, counted after the "N | "
// gutter: the separator space and the indent spaces together are the
// cells the source position sits at. Returns nullopt when the line does
// not look like a caret line.
std::optional<u32> parse_caret(const std::string_view caret_line) {
  const usize bar = caret_line.find('|');
  if (bar == std::string_view::npos) {
    return std::nullopt;
  }
  u32 cells = 0;
  for (usize i = bar + 1; i < caret_line.size(); ++i) {
    if (caret_line[i] == ' ') {
      ++cells;
      continue;
    }
    if (caret_line[i] == '^') {
      return cells;
    }
    return std::nullopt;
  }
  return std::nullopt;
}

}  // namespace

extern "C" i32 LLVMFuzzerTestOneInput(const u8* data, usize size) {
  if (size < 4) {
    return 0;
  }
  // The last four bytes pick the span, so the fuzzer explores the
  // arithmetic rather than the buffer.
  const u32 offset = (static_cast<u32>(data[size - 4]) << 24) |
                     (static_cast<u32>(data[size - 4 + 1]) << 16) |
                     (static_cast<u32>(data[size - 4 + 2]) << 8) |
                     static_cast<u32>(data[size - 4 + 3]);
  const u32 length = static_cast<u32>(data[size - 2]) * 64u;

  mem::Arena arena;
  arena.reserve(1u << 20);
  diag::DiagBag bag{arena, i18n::Language::EnUs};
  const u32 index = bag.emit_untranslated(
      diag::Severity::Error, diag::Stage::Lexer, 1,
      diag::Span{.file = 1, .offset = offset, .length = length}, "fuzz");
  const diag::Diagnostic* const diag = bag.at(index);
  if (diag == nullptr) {
    return 0;
  }

  fmt::memory_buffer out;
  diag::render(*diag, out, {}, fetch, nullptr);
  const std::string_view text(out.data(), out.size());

  // Out of range is a documented answer, not a failure: the renderer
  // prints the raw offset and stops. An offset at the very end prints
  // the raw form too, because no line holds it.
  if (offset >= SOURCE.size()) {
    return 0;
  }

  // Find the header and the caret line, and hold each against the
  // position the source says the span starts at.
  const Located span_start = locate(SOURCE, offset);
  std::optional<Located> header;
  std::optional<u32> caret;
  usize at = 0;
  while (at < text.size()) {
    const usize eol = text.find('\n', at);
    const std::string_view line = text.substr(
        at, eol == std::string_view::npos ? text.size() - at : eol - at);
    if (!header.has_value()) {
      header = parse_header(line);
    }
    if (!caret.has_value()) {
      caret = parse_caret(line);
    }
    if (eol == std::string_view::npos) {
      break;
    }
    at = eol + 1;
  }
  if (!header.has_value() || !caret.has_value()) {
    return 0;
  }
  // A disagreement is a rendering defect, and libFuzzer turns the
  // abort into a minimizing reproducer.
  if (header->line != span_start.line || header->scalar != span_start.scalar ||
      *caret != span_start.cells) {
    __builtin_trap();
  }
  return 0;
}
