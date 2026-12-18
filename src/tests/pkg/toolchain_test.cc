// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pkg/toolchain.h"

#include <optional>
#include <string_view>
#include <utility>

#include "diag/bag.h"
#include "diag/diagnostic.h"
#include "diag/span.h"
#include "doctest/doctest.h"
#include "fpag/base/result.h"
#include "fpag/mem/arena.h"
#include "i18n/language.h"
#include "source/source.h"

namespace pkg {

namespace {

struct Fixture {
  mem::Arena arena;
  diag::DiagBag bag{arena, i18n::Language::EnUs};

  Fixture() { arena.reserve(1u << 20); }
};

base::Result<Toolchain, diag::Reported> parse(Fixture& f,
                                              std::string_view bytes) {
  return parse_toolchain(bytes, ".alcy/toolchain.toml", source::UNKNOWN_FILE,
                         f.bag, f.arena);
}

}  // namespace

TEST_CASE("Toolchain parses a linker driver") {
  Fixture f;
  base::Result<Toolchain, diag::Reported> result =
      parse(f, "linker = \"lld\"\n");
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  CHECK(std::move(result).unwrap().linker == "lld");
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Toolchain without a linker means defaults") {
  Fixture f;
  base::Result<Toolchain, diag::Reported> empty = parse(f, "");
  CHECK(empty.is_ok());
  if (!empty.is_ok()) {
    return;
  }
  CHECK(std::move(empty).unwrap().linker.empty());
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Toolchain rejects unknown keys") {
  Fixture f;
  base::Result<Toolchain, diag::Reported> result =
      parse(f, "linker = \"lld\"\nfrobnicator = 3\n");
  CHECK(result.is_err());
  CHECK(f.bag.has_errors());
}

TEST_CASE("Toolchain rejects a mistyped linker") {
  Fixture f;
  CHECK(parse(f, "linker = 3\n").is_err());
  CHECK(f.bag.has_errors());
}

TEST_CASE("Toolchain parses link arguments in order") {
  Fixture f;
  base::Result<Toolchain, diag::Reported> result =
      parse(f, "link-args = [\"-lm\", \"-pthread\"]\n");
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  const Toolchain tool = std::move(result).unwrap();
  CHECK(tool.link_args.size() == 2);
  if (tool.link_args.size() != 2) {
    return;
  }
  CHECK(tool.link_args[0] == "-lm");
  CHECK(tool.link_args[1] == "-pthread");
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Toolchain without link arguments means an empty list") {
  Fixture f;
  base::Result<Toolchain, diag::Reported> result =
      parse(f, "linker = \"lld\"\n");
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  CHECK(std::move(result).unwrap().link_args.empty());
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Toolchain rejects link arguments that are not a list") {
  Fixture f;
  CHECK(parse(f, "link-args = \"-lm\"\n").is_err());
  CHECK(f.bag.has_errors());
}

TEST_CASE("Toolchain rejects a link argument that is not text") {
  Fixture f;
  CHECK(parse(f, "link-args = [\"-lm\", 3]\n").is_err());
  CHECK(f.bag.has_errors());
}

TEST_CASE("Toolchain parses a freestanding flag") {
  Fixture f;
  base::Result<Toolchain, diag::Reported> result =
      parse(f, "freestanding = true\n");
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  CHECK(std::move(result).unwrap().freestanding);
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Toolchain without the freestanding flag is hosted") {
  Fixture f;
  base::Result<Toolchain, diag::Reported> result =
      parse(f, "linker = \"lld\"\n");
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  CHECK(!std::move(result).unwrap().freestanding);
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Toolchain rejects a mistyped freestanding flag") {
  Fixture f;
  CHECK(parse(f, "freestanding = \"yes\"\n").is_err());
  CHECK(f.bag.has_errors());
}

TEST_CASE("Toolchain rejects broken TOML") {
  Fixture f;
  CHECK(parse(f, "[[unclosed\n").is_err());
  CHECK(f.bag.has_errors());
}

TEST_CASE("Toolchain unknown keys point at the key") {
  Fixture f;
  constexpr std::string_view BYTES = "frobnicator = 3\n";
  CHECK(parse_toolchain(BYTES, ".alcy/toolchain.toml", 3, f.bag, f.arena)
            .is_err());
  const diag::Diagnostic* const diagnostic = f.bag.at(0);
  CHECK(diagnostic != nullptr);
  if (diagnostic == nullptr) {
    return;
  }
  const std::optional<diag::Span> primary = diagnostic->primary_text_span();
  CHECK(primary.has_value());
  if (!primary.has_value()) {
    return;
  }
  CHECK(primary->offset == BYTES.find("frobnicator"));
  CHECK(primary->length == std::string_view("frobnicator").size());
}

}  // namespace pkg
