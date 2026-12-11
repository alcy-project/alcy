// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "ssg/discover.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "doctest/doctest.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/io/temp_dir.h"
#include "ssg/catalog.h"
#include "ssg/documents.h"
#include "ssg/markdown.h"

namespace {

using TempDir = io::TempDir;

void write_file(TempDir& dir, std::string_view rel, std::string_view content) {
  CHECK(dir.write_file(rel, content));
}

ssg::Catalog catalog_with(std::vector<std::string> languages,
                          std::string default_language) {
  ssg::Catalog catalog;
  catalog.languages = std::move(languages);
  catalog.default_language = std::move(default_language);
  return catalog;
}

std::string err_of(auto&& result) {
  CHECK(result.is_err());
  if (result.is_ok()) {
    return {};
  }
  return std::move(result).unwrap_err();
}

}  // namespace

TEST_CASE("the guide walks every language tree in number order") {
  TempDir dir = TempDir::create_unique("discover-guide-");
  write_file(dir, "en/02-second.md", "# Second\n\nprose\n");
  write_file(dir, "en/01-first.md", "# First\n\nprose\n");
  write_file(dir, "en/advanced/03-third.md", "# Third\n\nprose\n");
  write_file(dir, "ja/01-first.md", "# Hajime\n\nprose\n");

  auto pages =
      ssg::discover_guide(dir.path(), catalog_with({"en", "ja"}, "en"));
  CHECK(pages.is_ok());
  if (pages.is_err()) {
    return;
  }
  const std::vector<ssg::DocSource>& found = pages.value();
  CHECK(found.size() == 4);
  if (found.size() != 4) {
    return;
  }
  // Same order and path in two languages: the default tree first.
  CHECK(found[0].language == "en");
  CHECK(found[0].path == "guide/first.html");
  CHECK(found[0].title == "First");
  CHECK(found[0].order == 1);
  CHECK(found[1].language == "ja");
  CHECK(found[1].path == "guide/first.html");
  CHECK(found[1].title == "Hajime");
  CHECK(found[2].path == "guide/second.html");
  CHECK(found[2].order == 2);
  // A subdirectory keeps its place under guide/.
  CHECK(found[3].path == "guide/advanced/third.html");
  CHECK(found[3].order == 3);
}

TEST_CASE("a language with no directory yet falls back quietly") {
  TempDir dir = TempDir::create_unique("discover-guide-");
  write_file(dir, "en/01-first.md", "# First\n");
  auto pages =
      ssg::discover_guide(dir.path(), catalog_with({"en", "ja"}, "en"));
  CHECK(pages.is_ok());
  if (pages.is_ok()) {
    CHECK(pages.value().size() == 1);
  }
}

TEST_CASE("a guide with no default pages cannot form a page set") {
  TempDir dir = TempDir::create_unique("discover-guide-");
  write_file(dir, "ja/01-first.md", "# Hajime\n");
  auto pages =
      ssg::discover_guide(dir.path(), catalog_with({"en", "ja"}, "en"));
  CHECK(err_of(pages).find("has no guide pages") != std::string::npos);
}

TEST_CASE("a guide file without its number is rejected by name") {
  TempDir dir = TempDir::create_unique("discover-guide-");
  write_file(dir, "en/start.md", "# Start\n");
  auto pages = ssg::discover_guide(dir.path(), catalog_with({"en"}, "en"));
  CHECK(err_of(pages) == "en/start.md: guide files are named NN-slug.md");
}

TEST_CASE("two guide files may not share a number") {
  TempDir dir = TempDir::create_unique("discover-guide-");
  write_file(dir, "en/01-alpha.md", "# Alpha\n");
  write_file(dir, "en/01-beta.md", "# Beta\n");
  auto pages = ssg::discover_guide(dir.path(), catalog_with({"en"}, "en"));
  CHECK(err_of(pages) ==
        "en/01-beta.md: the number 1 is already used by en/01-alpha.md");
}

TEST_CASE("a translated page with no default counterpart is named") {
  TempDir dir = TempDir::create_unique("discover-guide-");
  write_file(dir, "en/01-first.md", "# First\n");
  write_file(dir, "ja/09-only.md", "# Dake\n");
  auto pages =
      ssg::discover_guide(dir.path(), catalog_with({"en", "ja"}, "en"));
  CHECK(err_of(pages) == "ja/09-only.md: no en page at guide/only.html");
}

TEST_CASE("a guide page must open with its title") {
  TempDir dir = TempDir::create_unique("discover-guide-");
  write_file(dir, "en/01-first.md", "plain prose, no heading\n");
  auto pages = ssg::discover_guide(dir.path(), catalog_with({"en"}, "en"));
  CHECK(err_of(pages) ==
        "en/01-first.md: the file must open with a level-1 heading");
}

TEST_CASE("the spec reads in its declared order, the rest appended") {
  TempDir dir = TempDir::create_unique("discover-spec-");
  write_file(dir, "types.md", "# Types\n\nprose\n");
  write_file(dir, "overview.md", "# Overview\n\nsee `types.md` here\n");
  write_file(dir, "extra.md", "# Extra\n");
  write_file(dir, "grammar.ebnf", "rules\n");

  auto pages = ssg::discover_spec(dir.path());
  CHECK(pages.is_ok());
  if (pages.is_err()) {
    return;
  }
  const std::vector<ssg::DocSource>& found = pages.value();
  CHECK(found.size() == 3);
  if (found.size() != 3) {
    return;
  }
  CHECK(found[0].path == "reference/overview.html");
  CHECK(found[0].order == 0);
  CHECK(found[1].path == "reference/types.html");
  CHECK(found[1].order == 3);
  // An unlisted file sorts after every listed one.
  CHECK(found[2].path == "reference/extra.html");
  CHECK(found[2].order == 15);
  // Sibling mentions become links during discovery.
  bool linked = false;
  for (const ssg::Block& block : found[0].blocks) {
    if (block.text.find("[`types.md`](types.html)") != std::string::npos) {
      linked = true;
    }
  }
  CHECK(linked);
}

TEST_CASE("spec assets are the grammar and text files, by path") {
  TempDir dir = TempDir::create_unique("discover-spec-");
  write_file(dir, "grammar.ebnf", "rules\n");
  write_file(dir, "notes.txt", "notes\n");
  write_file(dir, "page.md", "# Page\n");
  write_file(dir, "image.png", "bytes\n");
  write_file(dir, "noext", "bytes\n");

  auto assets = ssg::discover_spec_assets(dir.path());
  CHECK(assets.is_ok());
  if (assets.is_err()) {
    return;
  }
  const std::vector<ssg::SpecAsset>& found = assets.value();
  CHECK(found.size() == 2);
  if (found.size() != 2) {
    return;
  }
  CHECK(found[0].source_rel == "grammar.ebnf");
  CHECK(found[0].path == "reference/grammar.ebnf");
  CHECK(found[1].source_rel == "notes.txt");
  CHECK(found[1].path == "reference/notes.txt");

  auto missing = ssg::discover_spec_assets(dir.join("missing"));
  CHECK(missing.is_err());
}

TEST_CASE("the tools tree reads in its declared order") {
  TempDir dir = TempDir::create_unique("discover-tools-");
  write_file(dir, "build.md", "# Build\n");
  write_file(dir, "index.md", "# Index\n");
  write_file(dir, "zzz.md", "# Zzz\n");

  auto pages = ssg::discover_tools(dir.path());
  CHECK(pages.is_ok());
  if (pages.is_err()) {
    return;
  }
  const std::vector<ssg::DocSource>& found = pages.value();
  CHECK(found.size() == 3);
  if (found.size() != 3) {
    return;
  }
  CHECK(found[0].path == "tools/index.html");
  CHECK(found[0].order == 0);
  CHECK(found[1].path == "tools/build.html");
  CHECK(found[1].order == 1);
  CHECK(found[2].path == "tools/zzz.html");
  CHECK(found[2].order == 11);
}

TEST_CASE("discovery in a missing directory is an error") {
  TempDir dir = TempDir::create_unique("discover-missing-");
  CHECK(ssg::discover_spec(dir.join("missing")).is_err());
  CHECK(ssg::discover_tools(dir.join("missing")).is_err());
}
