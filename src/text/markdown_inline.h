// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "fpag/base/numeric.h"

namespace text {

// One node of the inline markup layer shared by the site generator
// and the diagnostics renderer. Block structure is the caller's
// concern; this parses a single inline run.
//
// The grammar is deliberately small and stable:
//   backslash escapes one byte (`\*` is a literal `*`),
//   `code`    - no markup inside; the contents are taken verbatim,
//   [label](url) - the label parses recursively without links inside,
//   **strong** and `*em*` - the body parses recursively without links,
// an unmatched opener renders as literal text.
// Links parse only at the top level; nested strong/em/link labels do
// not carry links. The parser never fails: input either pairs or
// passes through as literal text.
enum class InlineKind : u8 {
  Text,
  Code,
  Strong,
  Em,
  Link,
};

struct InlineNode {
  InlineKind kind = InlineKind::Text;
  // Text and Code carry their contents. Text is unescaped source text;
  // each sink applies its own escaping. Inline markup never appears in
  // Text.
  std::string text;
  // Link destination as written (entities are not decoded).
  std::string url;
  // Strong, Em and Link children.
  std::vector<InlineNode> children;
};

std::vector<InlineNode> parse_inline(std::string_view source);

}  // namespace text
