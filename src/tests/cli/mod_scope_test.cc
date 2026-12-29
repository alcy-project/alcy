// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "cli/mod_scope.h"

#include <string>
#include <vector>

#include "diag/bag.h"
#include "diag/diagnostic.h"
#include "doctest/doctest.h"
#include "fpag/mem/arena.h"
#include "i18n/language.h"
#include "source/source.h"

namespace cli {

TEST_CASE("A module scope reads its file's whole subtree") {
  // The module's own file, bare and under a directory prefix.
  CHECK(file_in_module("main.al", "main"));
  CHECK(file_in_module("/tmp/pkg/main.al", "main"));
  // A nested module is inside the scope; a name that merely begins
  // with the same letters is not.
  CHECK(file_in_module("utils/io.al", "utils"));
  CHECK(file_in_module("/tmp/pkg/utils/io.al", "utils"));
  CHECK_FALSE(file_in_module("utilsio.al", "utils"));
  CHECK_FALSE(file_in_module("main.al", "utils"));
  // A parent scope does not reach up: the nested file is not the
  // nested module's parent.
  CHECK_FALSE(file_in_module("utils.al", "utils/io"));
}

TEST_CASE("A module path reads the same subtree as its files") {
  CHECK(module_in_scope("utils", "utils"));
  CHECK(module_in_scope("utils/io", "utils"));
  CHECK_FALSE(module_in_scope("main", "utils"));
  CHECK_FALSE(module_in_scope("utilsified", "utils"));
  CHECK_FALSE(module_in_scope("utils", "utils/io"));
}

TEST_CASE("The module set is what the run read under the root") {
  source::SourceManager sources;
  (void)sources.add_virtual("main.al", "fn main() -> i32 {\n  ret 0\n}\n");
  (void)sources.add_virtual("utils/io.al", "fn deep() {}\n");
  (void)sources.add_virtual("alcy.toml", "[package]\n");

  const std::vector<std::string> bare = package_modules(sources, ".");
  CHECK(bare.size() == 2);
  CHECK(bare[0] == "main");
  CHECK(bare[1] == "utils/io");

  const std::vector<std::string> rooted = package_modules(sources, "/tmp/pkg");
  // Nothing loaded lies under that root.
  CHECK(rooted.empty());
  (void)sources.add_virtual("/tmp/pkg/extra.al", "fn extra() {}\n");
  const std::vector<std::string> found = package_modules(sources, "/tmp/pkg");
  CHECK(found.size() == 1);
  CHECK(found[0] == "extra");
}

TEST_CASE("A module scope that names nothing known is refused") {
  mem::Arena arena;
  arena.reserve(1u << 20);
  diag::DiagBag bag{arena, i18n::Language::EnUs};
  const std::vector<std::string> modules{"main", "utils/io"};
  const std::vector<std::string> none;
  const std::vector<std::string> known{std::string("main")};
  const std::vector<std::string> typo{std::string("maain")};

  CHECK(validate_mods(bag, modules, none));
  CHECK(validate_mods(bag, modules, known));
  CHECK(bag.size() == 0);

  CHECK_FALSE(validate_mods(bag, modules, typo));
  CHECK(bag.size() == 1);
  const diag::Diagnostic* diagnostic = bag.at(0);
  CHECK(diagnostic != nullptr);
  if (diagnostic == nullptr) {
    return;
  }
  CHECK(diagnostic->severity == diag::Severity::Error);
  CHECK(std::string(diagnostic->message).find("maain") != std::string::npos);
  // The closest module's name rides the note.
  CHECK(diagnostic->note_count == 1);
  CHECK(std::string(diagnostic->notes[0].message).find("main") !=
        std::string::npos);
}

}  // namespace cli
