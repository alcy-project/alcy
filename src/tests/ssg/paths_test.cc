// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "ssg/paths.h"

#include <string>
#include <string_view>
#include <vector>

#include "doctest/doctest.h"

namespace {

std::vector<std::string> segments(std::string_view path) {
  std::vector<std::string> out;
  for (const std::string_view part : ssg::split_segments(path)) {
    out.emplace_back(part);
  }
  return out;
}

}  // namespace

TEST_CASE("segments drop empties and dots but keep parents") {
  CHECK(segments("").empty());
  CHECK(segments("/").empty());
  CHECK(segments(".").empty());
  CHECK(segments("a/b") == std::vector<std::string>{"a", "b"});
  CHECK(segments("/a//b/") == std::vector<std::string>{"a", "b"});
  CHECK(segments("a/./b") == std::vector<std::string>{"a", "b"});
  CHECK(segments("../a") == std::vector<std::string>{"..", "a"});
}

TEST_CASE("normalization resolves dots within the leading root") {
  CHECK(ssg::normalize_posix("") == "");
  CHECK(ssg::normalize_posix("/") == "/");
  CHECK(ssg::normalize_posix(".") == ".");
  CHECK(ssg::normalize_posix("a/b/") == "a/b/");
  CHECK(ssg::normalize_posix("a//b") == "a/b");
  CHECK(ssg::normalize_posix("a/./b") == "a/b");
  CHECK(ssg::normalize_posix("a/../b") == "b");
  CHECK(ssg::normalize_posix("../a") == "../a");
  CHECK(ssg::normalize_posix("../../x") == "../../x");
  CHECK(ssg::normalize_posix("/../a") == "/a");
  CHECK(ssg::normalize_posix("a/..") == ".");
  CHECK(ssg::normalize_posix("/a/..") == "/");
}

TEST_CASE("joining an absolute entry answers with the entry") {
  CHECK(ssg::join_posix("", "a/b") == "a/b");
  CHECK(ssg::join_posix("a", "") == "a");
  CHECK(ssg::join_posix("a", "b") == "a/b");
  CHECK(ssg::join_posix("a/", "b") == "a/b");
  CHECK(ssg::join_posix("a", "/abs") == "/abs");
  CHECK(ssg::join_posix("a", "../b") == "b");
  CHECK(ssg::join_posix("/a", "b") == "/a/b");
  CHECK(ssg::join_posix({"a", "b", "c"}) == "a/b/c");
  CHECK(ssg::join_posix({"", "x"}) == "x");
  CHECK(ssg::join_posix({"a", ""}) == "a");
  CHECK(ssg::join_posix({}).empty());
}

TEST_CASE("dirname and basename split at the last slash") {
  CHECK(ssg::dirname_posix("a/b/c") == "a/b");
  CHECK(ssg::dirname_posix("a") == ".");
  CHECK(ssg::dirname_posix("/a") == "/");
  CHECK(ssg::dirname_posix("/") == "/");
  CHECK(ssg::dirname_posix("a/b/") == "a/b");
  CHECK(ssg::dirname_posix("") == ".");

  CHECK(ssg::basename_posix("a/b/c.md") == "c.md");
  CHECK(ssg::basename_posix("a") == "a");
  CHECK(ssg::basename_posix("/").empty());
  CHECK(ssg::basename_posix("a/b/").empty());
  CHECK(ssg::basename_posix("").empty());
}

TEST_CASE("an extension is what follows the basename's last dot") {
  CHECK(ssg::extension_posix("a/b.md") == "md");
  CHECK(ssg::extension_posix("a/b") == "");
  CHECK(ssg::extension_posix("a.tar.gz") == "gz");
  CHECK(ssg::extension_posix(".hidden") == "hidden");
  CHECK(ssg::extension_posix("a/b.").empty());
  CHECK(ssg::extension_posix("a.b/c").empty());
}

TEST_CASE("relative paths climb out of the shared prefix") {
  CHECK(ssg::relative_posix("a/b", "a/c/d") == "../c/d");
  CHECK(ssg::relative_posix("a/b", "a/b").empty());
  CHECK(ssg::relative_posix("a", "a/b") == "b");
  CHECK(ssg::relative_posix("a/b", "x/y") == "../../x/y");
  CHECK(ssg::relative_posix("", "a/b") == "a/b");
  CHECK(ssg::relative_posix("a/b", "") == "../../");
  CHECK(ssg::relative_posix("/a/b", "/a/c") == "../c");
}

TEST_CASE("trimming takes only spaces and tabs at the edges") {
  CHECK(ssg::trim_view("  hi\t ") == "hi");
  CHECK(ssg::trim_view("hi") == "hi");
  CHECK(ssg::trim_view("   ").empty());
  CHECK(ssg::trim_view("").empty());
  CHECK(ssg::trim_view(" a b ") == "a b");
}

TEST_CASE("lowercase folds ASCII letters only") {
  CHECK(ssg::lowercase("AbC-XYz09") == "abc-xyz09");
  CHECK(ssg::lowercase("").empty());
  CHECK(ssg::lowercase("already") == "already");
}
