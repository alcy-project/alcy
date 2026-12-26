// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "diag/markup.h"

#include <string>
#include <string_view>
#include <vector>

#include "fpag/term/style.h"
#include "text/markdown_inline.h"

namespace diag {

namespace {

void append_bytes(fmt::memory_buffer& out, std::string_view text) {
  if (!text.empty()) {
    out.append(text.data(), text.data() + text.size());
  }
}

void begin_style(fmt::memory_buffer& out,
                 bool enabled,
                 std::string_view color) {
  if (enabled) {
    append_bytes(out, color);
  }
}

void end_style(fmt::memory_buffer& out, bool enabled) {
  if (enabled) {
    append_bytes(out, term::RESET);
  }
}

void append_markup_nodes(fmt::memory_buffer& out,
                         bool color,
                         const std::vector<text::InlineNode>& nodes) {
  for (const text::InlineNode& node : nodes) {
    switch (node.kind) {
      case text::InlineKind::Text: append_bytes(out, node.text); break;
      case text::InlineKind::Code:
        begin_style(out, color, term::FG_CYAN);
        append_bytes(out, node.text);
        end_style(out, color);
        break;
      case text::InlineKind::Strong:
        begin_style(out, color, term::BOLD);
        append_markup_nodes(out, color, node.children);
        end_style(out, color);
        break;
      case text::InlineKind::Em:
        begin_style(out, color, term::ITALIC);
        append_markup_nodes(out, color, node.children);
        end_style(out, color);
        break;
      case text::InlineKind::Link:
        append_markup_nodes(out, color, node.children);
        break;
    }
  }
}

}  // namespace

void append_markup(fmt::memory_buffer& out,
                   bool color,
                   std::string_view message) {
  append_markup_nodes(out, color, text::parse_inline(message));
}

std::string consume_markup(std::string_view message,
                           bool color,
                           usize& visible) {
  fmt::memory_buffer out;
  append_markup(out, color, message);
  const std::string consumed(out.data(), out.size());
  visible = visible_width(consumed);
  return consumed;
}

usize visible_width(std::string_view text) {
  usize width = 0;
  usize at = 0;
  while (at < text.size()) {
    if (text[at] == '\x1b') {
      // An ANSI control sequence: a CSI runs from the introducer to its
      // final byte in @..~, and styles occupy no columns.
      at += 2;
      while (at < text.size() && (text[at] < '@' || text[at] > '~')) {
        ++at;
      }
      if (at < text.size()) {
        ++at;
      }
      continue;
    }
    ++width;
    ++at;
  }
  return width;
}

}  // namespace diag
