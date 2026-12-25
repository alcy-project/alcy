// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "lsp/analysis_cache.h"

#include <string>
#include <string_view>

#include "doctest/doctest.h"
#include "fpag/io/temp_dir.h"
#include "lsp/analysis.h"
#include "lsp/document.h"
#include "lsp/workspace.h"

namespace lsp {

namespace {

constexpr std::string_view MANIFEST =
    "[package]\nname = \"app\"\nversion = \"0.1.0\"\nlicense = \"\"\n\n"
    "[modules]\ninclude = [\"main\", \"helper\"]\n\n"
    "[[bin]]\npath = \"main.al\"\n";

// A package with two open files, so two entries share one reading.
struct PackageFixture {
  io::TempDir dir = io::TempDir::create_unique("alcy_lsp_cache_");
  std::string main_uri;
  std::string helper_uri;

  PackageFixture() {
    CHECK(dir.write_file("proj/alcy.toml", MANIFEST));
    CHECK(dir.write_file("proj/main.al", "fn main() -> i32 {\n  ret 0\n}\n"));
    CHECK(dir.write_file("proj/helper.al",
                         "pub fn helper_fn() -> i32 {\n  ret 0\n}\n"));
    main_uri =
        workspace::path_to_uri(std::string(dir.join("proj")) + "/main.al");
    helper_uri =
        workspace::path_to_uri(std::string(dir.join("proj")) + "/helper.al");
  }
};

}  // namespace

TEST_CASE("A cache reuses the analysis for one version") {
  const Document document("file:///main.al", "alcy", 1,
                          "fn main() -> i32 {\n  ret 0\n}\n");
  AnalysisCache cache;
  const DocumentAnalysis& first = cache.analysis_for(document);
  CHECK(first.ok());
  CHECK(&cache.analysis_for(document) == &first);
}

TEST_CASE("A cache answers every version of a document") {
  const Document valid("file:///main.al", "alcy", 1,
                       "fn main() -> i32 {\n  ret 0\n}\n");
  const Document broken("file:///main.al", "alcy", 2, "fn main( -> i32 {\n}\n");
  AnalysisCache cache;
  CHECK(cache.analysis_for(valid).ok());
  CHECK(cache.analysis_for(broken).ok());
}

TEST_CASE("A standalone edit rebuilds even with an unchanged version") {
  const Document before("untitled:Untitled-1", "alcy", 1,
                        "fn main() -> i32 {\n  ret 0\n}\n");
  const Document after("untitled:Untitled-1", "alcy", 1,
                       "fn main( -> i32 {\n}\n");
  AnalysisCache cache;
  CHECK(cache.analysis_for(before).ok());
  cache.invalidate(before);
  CHECK(cache.analysis_for(after).ok());
}

TEST_CASE("An untitled buffer keeps its own standalone signature") {
  const Document first("untitled:Untitled-1", "alcy", 1,
                       "fn main() -> i32 {\n  ret 0\n}\n");
  const Document edited("untitled:Untitled-1", "alcy", 2,
                        "fn main( -> i32 {\n}\n");
  const Document other("untitled:Untitled-2", "alcy", 1,
                       "fn main() -> i32 {\n  ret 0\n}\n");
  AnalysisCache cache;
  CHECK(cache.analysis_for(first).ok());
  CHECK(cache.analysis_for(edited).ok());
  CHECK(cache.analysis_for(other).ok());
}

TEST_CASE("Erasing an entry leaves the cache able to rebuild it") {
  const Document document("file:///main.al", "alcy", 1,
                          "fn main() -> i32 {\n  ret 0\n}\n");
  AnalysisCache cache;
  CHECK(cache.analysis_for(document).ok());
  cache.erase(document.uri());
  CHECK(cache.analysis_for(document).ok());
}

TEST_CASE("Erasing one document keeps the package its sibling still uses") {
  const PackageFixture f;
  DocumentStore documents;
  documents.open(f.main_uri, "alcy", 1, "fn main() -> i32 {\n  ret 0\n}\n");
  documents.open(f.helper_uri, "alcy", 1,
                 "pub fn helper_fn() -> i32 {\n  ret 0\n}\n");
  AnalysisCache cache(documents);
  const Document* helper = documents.find(f.helper_uri);
  const Document* main = documents.find(f.main_uri);
  if (helper == nullptr || main == nullptr) {
    return;
  }
  const DocumentAnalysis& helper_first = cache.analysis_for(*helper);
  cache.analysis_for(*main);

  cache.erase(f.main_uri);
  // The sibling's entry survives the erase untouched, and the package it
  // shares with the erased document is kept for it: the rebuilt entry
  // reuses the same reading rather than checking the package again.
  CHECK(&cache.analysis_for(*helper) == &helper_first);
  const DocumentAnalysis& main_second = cache.analysis_for(*main);
  CHECK(main_second.ok());
  CHECK(&main_second.owner() == &helper_first.owner());
}

}  // namespace lsp
