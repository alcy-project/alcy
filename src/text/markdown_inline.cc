// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "text/markdown_inline.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace text {

namespace {

// Index of the `]` closing the label opened at `start`, or npos.
// Brackets nest; a backslash escapes one byte.
usize label_end(std::string_view text, usize start) {
  usize depth = 0;
  for (usize index = start; index < text.size(); index++) {
    const char c = text[index];
    if (c == '\\') {
      index++;
    } else if (c == '[') {
      depth++;
    } else if (c == ']') {
      depth--;
      if (depth == 0) {
        return index;
      }
    }
  }
  return std::string_view::npos;
}

void parse_into(std::string_view text,
                bool allow_links,
                std::vector<InlineNode>& out) {
  std::string pending;
  const auto flush = [&]() {
    if (!pending.empty()) {
      InlineNode node;
      node.kind = InlineKind::Text;
      node.text = std::move(pending);
      out.push_back(std::move(node));
      pending.clear();
    }
  };
  usize index = 0;
  while (index < text.size()) {
    const char c = text[index];
    if (c == '\\' && index + 1 < text.size()) {
      pending += text[index + 1];
      index += 2;
      continue;
    }
    if (c == '`') {
      const usize end = text.find('`', index + 1);
      if (end != std::string_view::npos) {
        flush();
        InlineNode node;
        node.kind = InlineKind::Code;
        node.text = std::string(text.substr(index + 1, end - index - 1));
        out.push_back(std::move(node));
        index = end + 1;
        continue;
      }
      pending += c;
      ++index;
      continue;
    }
    if (allow_links && c == '[') {
      const usize close = label_end(text, index);
      if (close != std::string_view::npos && close + 1 < text.size() &&
          text[close + 1] == '(') {
        const usize url_end = text.find(')', close + 2);
        if (url_end != std::string_view::npos) {
          flush();
          InlineNode node;
          node.kind = InlineKind::Link;
          node.url = std::string(text.substr(close + 2, url_end - close - 2));
          parse_into(text.substr(index + 1, close - index - 1),
                     /*allow_links=*/false, node.children);
          out.push_back(std::move(node));
          index = url_end + 1;
          continue;
        }
      }
      pending += c;
      ++index;
      continue;
    }
    if (c == '*') {
      if (index + 1 < text.size() && text[index + 1] == '*') {
        const usize end = text.find("**", index + 2);
        if (end != std::string_view::npos) {
          flush();
          InlineNode node;
          node.kind = InlineKind::Strong;
          parse_into(text.substr(index + 2, end - index - 2),
                     /*allow_links=*/false, node.children);
          out.push_back(std::move(node));
          index = end + 2;
          continue;
        }
        // No closing marker anywhere: a stray `**` is literal text.
        pending += "**";
        index += 2;
        continue;
      }
      const usize end = text.find('*', index + 1);
      if (end != std::string_view::npos) {
        flush();
        InlineNode node;
        node.kind = InlineKind::Em;
        parse_into(text.substr(index + 1, end - index - 1),
                   /*allow_links=*/false, node.children);
        out.push_back(std::move(node));
        index = end + 1;
        continue;
      }
      pending += c;
      ++index;
      continue;
    }
    pending += c;
    ++index;
  }
  flush();
}

}  // namespace

std::vector<InlineNode> parse_inline(std::string_view source) {
  std::vector<InlineNode> nodes;
  parse_into(source, /*allow_links=*/true, nodes);
  return nodes;
}

}  // namespace text
