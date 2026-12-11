// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "ssg/highlight.h"

#include <string>
#include <utility>

#include "doctest/doctest.h"
#include "fpag/base/result.h"
#include "fpag/io/temp_dir.h"
#include "ssg/paths.h"
#include "tests/ssg/cases.h"

namespace {

std::string highlights_path() {
  const std::string root = ssg_test::repo_root();
  if (root.empty()) {
    return {};
  }
  return ssg::join_posix(
      {root, "treesitter", "queries", "alcy", "highlights.scm"});
}

}  // namespace

TEST_CASE("a highlighter with no query escapes its code plainly") {
  const ssg::Highlight highlighter;
  CHECK(highlighter.highlight_code("a < b & c > d") ==
        "a &lt; b &amp; c &gt; d");
  CHECK(highlighter.highlight_code("").empty());
}

TEST_CASE("a missing highlights query is an error, not a silent pass") {
  auto created = ssg::create_highlighter("no-such-highlights.scm");
  CHECK(created.is_err());
  if (created.is_err()) {
    CHECK(std::move(created).unwrap_err() ==
          "cannot read the highlights query: no-such-highlights.scm");
  }
}

TEST_CASE("a highlights query that does not parse names its offset") {
  io::TempDir dir = io::TempDir::create_unique("highlight-query-");
  CHECK(dir.write_file("highlights.scm", "(((("));
  auto created = ssg::create_highlighter(dir.join("highlights.scm"));
  CHECK(created.is_err());
  if (created.is_err()) {
    CHECK(std::move(created).unwrap_err().starts_with(
        "the highlights query did not parse at offset "));
  }
}

TEST_CASE("the shipped query highlights code by capture kind") {
  const std::string path = highlights_path();
  CHECK(!path.empty());
  if (path.empty()) {
    return;
  }
  auto created = ssg::create_highlighter(path);
  CHECK(created.is_ok());
  if (created.is_err()) {
    return;
  }
  ssg::Highlight highlighter = std::move(created).unwrap();

  const std::string html =
      highlighter.highlight_code("fn main() -> i32 {\n  ret 42\n}\n");
  // The keyword token, the function's name (whose specific capture
  // beats the generic variable one by priority), the builtin type,
  // and the integer literal each carry their capture's classes.
  CHECK(html.find("<span class=\"hl-keyword\">fn</span>") != std::string::npos);
  CHECK(html.find("<span class=\"hl-function\">main</span>") !=
        std::string::npos);
  CHECK(html.find("<span class=\"hl-type hl-type-builtin\">i32</span>") !=
        std::string::npos);
  CHECK(html.find("<span class=\"hl-number\">42</span>") != std::string::npos);
  CHECK(html.find("<span class=\"hl-keyword hl-keyword-control\">ret</span>") !=
        std::string::npos);
  // Nothing outside a capture is left unescaped.
  CHECK(html.find("<std::") == std::string::npos);
}

TEST_CASE("highlighted code still escapes what it does not capture") {
  const std::string path = highlights_path();
  CHECK(!path.empty());
  if (path.empty()) {
    return;
  }
  auto created = ssg::create_highlighter(path);
  if (created.is_err()) {
    CHECK(created.is_ok());
    return;
  }
  const ssg::Highlight highlighter = std::move(created).unwrap();
  const std::string html = highlighter.highlight_code("a < b");
  // The identifiers carry the fallback capture; the operator between
  // them is escaped text, never markup of its own.
  CHECK(html.find("<span class=\"hl-variable\">a</span>") != std::string::npos);
  CHECK(html.find("&lt;") != std::string::npos);
  CHECK(html.find(" < ") == std::string::npos);
}

TEST_CASE("a moved-from highlighter falls back to plain escaping") {
  const std::string path = highlights_path();
  CHECK(!path.empty());
  if (path.empty()) {
    return;
  }
  auto created = ssg::create_highlighter(path);
  if (created.is_err()) {
    CHECK(created.is_ok());
    return;
  }
  ssg::Highlight highlighter = std::move(created).unwrap();
  ssg::Highlight* emptied = &highlighter;
  ssg::Highlight moved(std::move(highlighter));
  CHECK(moved.highlight_code("fn").find("hl-keyword") != std::string::npos);
  CHECK(emptied->highlight_code("a<b") == "a&lt;b");
}
