// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "text/markdown_inline.h"

#include <string>
#include <string_view>
#include <vector>

#include "doctest/doctest.h"

namespace text {

namespace {

std::vector<std::string> outline(const std::vector<InlineNode>& nodes) {
  std::vector<std::string> out;
  for (const InlineNode& node : nodes) {
    switch (node.kind) {
      case InlineKind::Text: out.push_back("text:" + node.text); break;
      case InlineKind::Code: out.push_back("code:" + node.text); break;
      case InlineKind::Strong:
        out.push_back("strong{");
        for (const std::string& part : outline(node.children)) {
          out.push_back("  " + part);
        }
        out.push_back("}");
        break;
      case InlineKind::Em:
        out.push_back("em{");
        for (const std::string& part : outline(node.children)) {
          out.push_back("  " + part);
        }
        out.push_back("}");
        break;
      case InlineKind::Link:
        out.push_back("link:" + node.url + "{");
        for (const std::string& part : outline(node.children)) {
          out.push_back("  " + part);
        }
        out.push_back("}");
        break;
    }
  }
  return out;
}

void expect_outline(std::string_view input, std::vector<std::string> expected) {
  const std::vector<InlineNode> nodes = parse_inline(input);
  CHECK(outline(nodes) == expected);
}

}  // namespace

TEST_CASE("Inline markup passes plain text through") {
  expect_outline("hello world", {"text:hello world"});
}

TEST_CASE("Inline markup reads a code span verbatim") {
  expect_outline("a `x < y` b", {"text:a ", "code:x < y", "text: b"});
}

TEST_CASE("Inline markup reads strong and emphasis") {
  expect_outline("**bold**", {"strong{", "  text:bold", "}"});
  expect_outline("*em*", {"em{", "  text:em", "}"});
  expect_outline("**a *b* c**", {"strong{", "  text:a ", "  em{", "    text:b",
                                 "  }", "  text: c", "}"});
}

TEST_CASE("Inline markup does not parse markup inside a code span") {
  expect_outline("`*not em*`", {"code:*not em*"});
}

TEST_CASE("Inline markup reads a link") {
  expect_outline("[label](guide/index.html)",
                 {"link:guide/index.html{", "  text:label", "}"});
}

TEST_CASE("Inline markup nests markup inside a link label") {
  expect_outline("[*em*](u)", {"link:u{", "  em{", "    text:em", "  }", "}"});
}

TEST_CASE("Inline markup does not nest links inside emphasis") {
  expect_outline("*[a](u)*", {"em{", "  text:[a](u)", "}"});
  expect_outline("**[a](u)**", {"strong{", "  text:[a](u)", "}"});
}

TEST_CASE("Inline markup escapes one byte with a backslash") {
  expect_outline("\\*not em*", {"text:*not em*"});
  expect_outline("\\`not code`", {"text:`not code`"});
  expect_outline("\\\\", {"text:\\"});
}

TEST_CASE("Inline markup leaves unmatched markers as literal text") {
  expect_outline("*em", {"text:*em"});
  expect_outline("**strong", {"text:**strong"});
  expect_outline("`code", {"text:`code"});
  expect_outline("[label", {"text:[label"});
  expect_outline("[label](unclosed", {"text:[label](unclosed"});
}

TEST_CASE("Inline markup tolerates an empty document") {
  expect_outline("", {});
}

TEST_CASE("Inline markup does not pair markers across lines oddly") {
  // A single stray star between pairs stays literal text.
  expect_outline("a * b", {"text:a * b"});
  expect_outline("a ** b", {"text:a ** b"});
}

}  // namespace text
