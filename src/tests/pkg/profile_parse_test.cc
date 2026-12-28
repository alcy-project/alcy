// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "diag/bag.h"
#include "diag/diagnostic.h"
#include "diag/span.h"
#include "doctest/doctest.h"
#include "fpag/base/result.h"
#include "fpag/mem/arena.h"
#include "i18n/language.h"
#include "opt/options.h"
#include "pkg/profile.h"
#include "source/source.h"

namespace pkg {

namespace {

struct Fixture {
  mem::Arena arena;
  diag::DiagBag bag{arena, i18n::Language::EnUs};

  Fixture() { arena.reserve(1u << 20); }
};

base::Result<Profiles, diag::Reported> parse(Fixture& f,
                                             std::string_view bytes) {
  return parse_profile(bytes, ".alcy/profile.toml", source::UNKNOWN_FILE, f.bag,
                       f.arena);
}

}  // namespace

TEST_CASE("Profile parses an optimizing table") {
  Fixture f;
  base::Result<Profiles, diag::Reported> result =
      parse(f, "[fast]\nopt-level = \"o2\"\n");
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  const Profiles profiles = std::move(result).unwrap();
  CHECK(profiles.tables.size() == 1);
  if (profiles.tables.size() != 1) {
    return;
  }
  CHECK(profiles.tables[0].name == "fast");
  CHECK(profiles.tables[0].settings.opt_level == opt::OptLevel::O2);
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile without a file means no tables") {
  Fixture f;
  base::Result<Profiles, diag::Reported> empty = parse(f, "");
  CHECK(empty.is_ok());
  if (!empty.is_ok()) {
    return;
  }
  CHECK(std::move(empty).unwrap().tables.empty());
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile without a key leaves it unset") {
  Fixture f;
  base::Result<Profiles, diag::Reported> result = parse(f, "[debug]\n");
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  const Profiles profiles = std::move(result).unwrap();
  CHECK(profiles.tables.size() == 1);
  if (profiles.tables.size() != 1) {
    return;
  }
  CHECK(!profiles.tables[0].settings.opt_level.has_value());
  CHECK(!profiles.tables[0].settings.debug_info.has_value());
  CHECK(!profiles.tables[0].settings.asserts.has_value());
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile rejects unknown keys") {
  Fixture f;
  base::Result<Profiles, diag::Reported> result =
      parse(f, "[release]\nopt-level = \"o2\"\nfrobnicator = 3\n");
  CHECK(result.is_err());
  CHECK(f.bag.has_errors());
}

TEST_CASE("Profile parses optimizer feature overrides") {
  Fixture f;
  base::Result<Profiles, diag::Reported> result =
      parse(f, "[release]\nopt-level = \"o2\"\n[release.opt]\ndce = false\n");
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  const Profiles profiles = std::move(result).unwrap();
  CHECK(profiles.tables.size() == 1);
  if (profiles.tables.size() != 1) {
    return;
  }
  CHECK(profiles.tables[0].settings.opt_overrides.size() == 1);
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile rejects unknown optimizer features") {
  Fixture f;
  CHECK(parse(f, "[release.opt]\nfrobnicator = true\n").is_err());
  CHECK(f.bag.has_errors());
}

TEST_CASE("Profile keeps table order") {
  Fixture f;
  base::Result<Profiles, diag::Reported> result =
      parse(f, "[first]\nopt-level = \"o0\"\n[second]\nopt-level = \"o3\"\n");
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  const Profiles profiles = std::move(result).unwrap();
  CHECK(profiles.tables.size() == 2);
  if (profiles.tables.size() != 2) {
    return;
  }
  CHECK(profiles.tables[0].name == "first");
  CHECK(profiles.tables[0].settings.opt_level == opt::OptLevel::O0);
  CHECK(profiles.tables[1].name == "second");
  CHECK(profiles.tables[1].settings.opt_level == opt::OptLevel::O3);
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile rejects a mistyped opt-level value") {
  Fixture f;
  CHECK(parse(f, "[fast]\nopt-level = \"yes\"\n").is_err());
  CHECK(f.bag.has_errors());
}

TEST_CASE("Profile parses an on-panic behavior") {
  Fixture f;
  base::Result<Profiles, diag::Reported> result =
      parse(f, "[debug]\non-panic = \"backtrace\"\n");
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  const Profiles profiles = std::move(result).unwrap();
  CHECK(profiles.tables.size() == 1);
  if (profiles.tables.size() != 1) {
    return;
  }
  CHECK(profiles.tables[0].name == "debug");
  CHECK(profiles.tables[0].settings.on_panic == OnPanic::Backtrace);
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile leaves on-panic unset when unnamed") {
  Fixture f;
  base::Result<Profiles, diag::Reported> result = parse(f, "[fast]\n");
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  const Profiles profiles = std::move(result).unwrap();
  CHECK(profiles.tables.size() == 1);
  if (profiles.tables.size() != 1) {
    return;
  }
  CHECK(!profiles.tables[0].settings.on_panic.has_value());
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile rejects an unknown on-panic behavior") {
  Fixture f;
  CHECK(parse(f, "[debug]\non-panic = \"unwind\"\n").is_err());
  CHECK(f.bag.has_errors());
}

TEST_CASE("Profile rejects a mistyped on-panic behavior") {
  Fixture f;
  CHECK(parse(f, "[debug]\non-panic = true\n").is_err());
  CHECK(f.bag.has_errors());
}

TEST_CASE("Profile rejects a key that is not a table") {
  Fixture f;
  CHECK(parse(f, "opt-level = \"o2\"\n").is_err());
  CHECK(f.bag.has_errors());
}

TEST_CASE("Profile rejects broken TOML") {
  Fixture f;
  CHECK(parse(f, "[unclosed\n").is_err());
  CHECK(f.bag.has_errors());
}

TEST_CASE("Profile parses an overflow-checks key") {
  Fixture f;
  base::Result<Profiles, diag::Reported> result =
      parse(f, "[fast]\noverflow-checks = false\n");
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  const Profiles profiles = std::move(result).unwrap();
  CHECK(profiles.tables.size() == 1);
  if (profiles.tables.size() != 1) {
    return;
  }
  CHECK(profiles.tables[0].settings.overflow_checks == false);
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile rejects a mistyped overflow-checks") {
  Fixture f;
  CHECK(parse(f, "[fast]\noverflow-checks = \"on\"\n").is_err());
  CHECK(f.bag.has_errors());
}

TEST_CASE("Profile parses every backend spelling") {
  for (const auto& [text, expected] :
       {std::pair{"auto", ProfileBackend::Auto},
        std::pair{"llvm", ProfileBackend::Llvm},
        std::pair{"direct", ProfileBackend::Direct}}) {
    Fixture f;
    const std::string bytes =
        std::string("[fast]\nbackend = \"") + text + "\"\n";
    base::Result<Profiles, diag::Reported> result = parse(f, bytes);
    CHECK(result.is_ok());
    if (!result.is_ok()) {
      continue;
    }
    const Profiles profiles = std::move(result).unwrap();
    CHECK(profiles.tables.size() == 1);
    if (profiles.tables.size() != 1) {
      continue;
    }
    CHECK(profiles.tables[0].settings.backend == expected);
    CHECK(profile_backend_name(expected) == text);
    CHECK(!f.bag.has_errors());
  }
}

TEST_CASE("Profile rejects an unknown backend") {
  Fixture f;
  CHECK(parse(f, "[fast]\nbackend = \"native\"\n").is_err());
  CHECK(f.bag.has_errors());
}

TEST_CASE("Profile rejects a mistyped backend") {
  Fixture f;
  CHECK(parse(f, "[fast]\nbackend = true\n").is_err());
  CHECK(f.bag.has_errors());
}

TEST_CASE("Profile names the on/off spellings the flags take") {
  CHECK(on_off_from_name("on") == OnOff::On);
  CHECK(on_off_from_name("off") == OnOff::Off);
  CHECK(!on_off_from_name("yes").has_value());
}

TEST_CASE("Profile type errors point at the value") {
  Fixture f;
  constexpr std::string_view BYTES = "[debug]\ndebug-info = \"yes\"\n";
  CHECK(parse_profile(BYTES, ".alcy/profile.toml", 3, f.bag, f.arena).is_err());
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
  CHECK(primary->offset == BYTES.find("\"yes\""));
  CHECK(primary->length == 5);
}

TEST_CASE("Profile parses an opt-level key") {
  Fixture f;
  base::Result<Profiles, diag::Reported> result =
      parse(f, "[fast]\nopt-level = \"o3\"\n");
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  const Profiles profiles = std::move(result).unwrap();
  CHECK(profiles.tables.size() == 1);
  if (profiles.tables.size() != 1) {
    return;
  }
  CHECK(profiles.tables[0].settings.opt_level == opt::OptLevel::O3);
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile rejects an unknown opt-level") {
  Fixture f;
  CHECK(parse(f, "[fast]\nopt-level = \"o9\"\n").is_err());
  CHECK(f.bag.has_errors());
}

TEST_CASE("Profile rejects a mistyped opt-level") {
  Fixture f;
  CHECK(parse(f, "[fast]\nopt-level = 3\n").is_err());
  CHECK(f.bag.has_errors());
}

TEST_CASE("Profile parses a debug-info key") {
  Fixture f;
  base::Result<Profiles, diag::Reported> result =
      parse(f, "[fast]\ndebug-info = \"full\"\n");
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  const Profiles profiles = std::move(result).unwrap();
  CHECK(profiles.tables.size() == 1);
  if (profiles.tables.size() != 1) {
    return;
  }
  CHECK(profiles.tables[0].settings.debug_info == DebugInfoLevel::Full);
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile rejects an unknown debug-info level") {
  Fixture f;
  CHECK(parse(f, "[fast]\ndebug-info = \"everything\"\n").is_err());
  CHECK(f.bag.has_errors());
}

TEST_CASE("Profile parses an asserts key") {
  Fixture f;
  base::Result<Profiles, diag::Reported> result =
      parse(f, "[fast]\nasserts = false\n");
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  const Profiles profiles = std::move(result).unwrap();
  CHECK(profiles.tables.size() == 1);
  if (profiles.tables.size() != 1) {
    return;
  }
  CHECK(profiles.tables[0].settings.asserts == false);
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile rejects a mistyped asserts") {
  Fixture f;
  CHECK(parse(f, "[fast]\nasserts = \"on\"\n").is_err());
  CHECK(f.bag.has_errors());
}

TEST_CASE("Profile spellings round trip the level names") {
  CHECK(opt::opt_level_from_name("o0") == opt::OptLevel::O0);
  CHECK(opt::opt_level_from_name("os") == opt::OptLevel::Os);
  CHECK(opt::opt_level_from_name("oz") == opt::OptLevel::Oz);
  CHECK(!opt::opt_level_from_name("O3").has_value());
  CHECK(opt::opt_level_name(opt::OptLevel::O2) == "o2");
  CHECK(debug_info_from_name("line") == DebugInfoLevel::Line);
  CHECK(!debug_info_from_name("everything").has_value());
  CHECK(debug_info_name(DebugInfoLevel::Full) == "full");
}

}  // namespace pkg
