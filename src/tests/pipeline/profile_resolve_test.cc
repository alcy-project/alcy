// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <algorithm>
#include <cstdlib>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diag/bag.h"
#include "diag/diagnostic.h"
#include "diag/origin.h"
#include "doctest/doctest.h"
#include "fpag/base/result.h"
#include "fpag/mem/arena.h"
#include "i18n/language.h"
#include "opt/features.h"
#include "opt/options.h"
#include "pipeline/profile.h"
#include "pkg/profile.h"
#include "tests/util/test_util.h"

namespace pipeline {

namespace {

struct Fixture {
  mem::Arena arena;
  diag::DiagBag bag{arena, i18n::Language::EnUs};

  Fixture() { arena.reserve(1u << 20); }
};

}  // namespace

TEST_CASE("Profile defaults to the debug built-in") {
  Fixture f;
  base::Result<BuildProfile, diag::Reported> result = resolve_profile(
      ProfileRequest{.opt_overrides = {}}, pkg::Profiles{}, f.bag);
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  const BuildProfile profile = std::move(result).unwrap();
  CHECK(profile.opt_level == opt::OptLevel::O0);
  CHECK(!profile.optimize());
  CHECK(profile.debug_info == pkg::DebugInfoLevel::Full);
  CHECK(!profile.debug_info_explicit);
  CHECK(profile.asserts);
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile resolves the release built-in") {
  Fixture f;
  base::Result<BuildProfile, diag::Reported> result =
      resolve_profile(ProfileRequest{.name = "release", .opt_overrides = {}},
                      pkg::Profiles{}, f.bag);
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  const BuildProfile profile = std::move(result).unwrap();
  CHECK(profile.opt_level == opt::OptLevel::O2);
  CHECK(profile.optimize());
  CHECK(!profile.asserts);
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile applies the keys a declared table lists") {
  Fixture f;
  const pkg::ProfileTable table{
      .name = "fast",
      .settings = pkg::ProfileSettings{.opt_level = opt::OptLevel::O2,
                                       .opt_overrides = {}}};
  const std::span<const pkg::ProfileTable> tables(&table, 1);
  base::Result<BuildProfile, diag::Reported> result =
      resolve_profile(ProfileRequest{.name = "fast", .opt_overrides = {}},
                      pkg::Profiles{.tables = tables}, f.bag);
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  CHECK(std::move(result).unwrap().optimize());
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile lets a table override a built-in key") {
  Fixture f;
  const pkg::ProfileTable table{
      .name = "debug",
      .settings = pkg::ProfileSettings{.opt_level = opt::OptLevel::O2,
                                       .opt_overrides = {}}};
  const std::span<const pkg::ProfileTable> tables(&table, 1);
  base::Result<BuildProfile, diag::Reported> result =
      resolve_profile(ProfileRequest{.name = "debug", .opt_overrides = {}},
                      pkg::Profiles{.tables = tables}, f.bag);
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  CHECK(std::move(result).unwrap().optimize());
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile keeps a built-in key a table leaves unset") {
  Fixture f;
  const pkg::ProfileTable table{.name = "release", .settings = {}};
  const std::span<const pkg::ProfileTable> tables(&table, 1);
  base::Result<BuildProfile, diag::Reported> result =
      resolve_profile(ProfileRequest{.name = "release", .opt_overrides = {}},
                      pkg::Profiles{.tables = tables}, f.bag);
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  CHECK(std::move(result).unwrap().optimize());
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile does not inherit the release keys") {
  Fixture f;
  const pkg::ProfileTable table{.name = "fast", .settings = {}};
  const std::span<const pkg::ProfileTable> tables(&table, 1);
  base::Result<BuildProfile, diag::Reported> result =
      resolve_profile(ProfileRequest{.name = "fast", .opt_overrides = {}},
                      pkg::Profiles{.tables = tables}, f.bag);
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  CHECK(!std::move(result).unwrap().optimize());
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile refuses a name nothing declares") {
  Fixture f;
  CHECK(resolve_profile(ProfileRequest{.name = "nope", .opt_overrides = {}},
                        pkg::Profiles{}, f.bag)
            .is_err());
  CHECK(tests::has_message(
      f.bag,
      "Unknown profile `nope`; the built-in profiles are debug "
      "and release, and .alcy/profile.toml defines the rest"));
}

TEST_CASE("Profile unknown name notes the closest profile") {
  Fixture f;
  CHECK(resolve_profile(ProfileRequest{.name = "debg", .opt_overrides = {}},
                        pkg::Profiles{}, f.bag)
            .is_err());
  bool noted = false;
  f.bag.for_each([&](const diag::Diagnostic& diagnostic) {
    if (diagnostic.message.starts_with("Unknown profile `debg`")) {
      CHECK(diagnostic.note_count == 1);
      if (diagnostic.note_count == 1) {
        CHECK(diagnostic.notes[0].message == "did you mean `debug`?");
      }
      noted = true;
    }
  });
  CHECK(noted);
}

TEST_CASE("Profile unknown name points at the selecting argument") {
  Fixture f;
  diag::Origin origin = diag::argument_origin(3, "--profile");
  origin.storage.argument.value_index = 4;
  origin.storage.argument.name = "profile";
  origin.storage.argument.has_name = true;
  origin.storage.argument.value = "nope";
  origin.storage.argument.has_value = true;
  CHECK(resolve_profile(
            ProfileRequest{
                .name = "nope", .name_origin = origin, .opt_overrides = {}},
            pkg::Profiles{}, f.bag)
            .is_err());
  const diag::Diagnostic* const only = f.bag.at(0);
  CHECK(only != nullptr);
  if (only != nullptr) {
    CHECK(only->has_primary);
    CHECK(only->primary.origin == origin);
  }
}

TEST_CASE("Profile aborts a panic unless told otherwise") {
  Fixture f;
  base::Result<BuildProfile, diag::Reported> result = resolve_profile(
      ProfileRequest{.opt_overrides = {}}, pkg::Profiles{}, f.bag);
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  CHECK(std::move(result).unwrap().on_panic == pkg::OnPanic::Abort);
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile applies a declared on-panic behavior") {
  Fixture f;
  const pkg::ProfileTable table{
      .name = "trace",
      .settings = pkg::ProfileSettings{.on_panic = pkg::OnPanic::Backtrace,
                                       .opt_overrides = {}}};
  const std::span<const pkg::ProfileTable> tables(&table, 1);
  base::Result<BuildProfile, diag::Reported> result =
      resolve_profile(ProfileRequest{.name = "trace", .opt_overrides = {}},
                      pkg::Profiles{.tables = tables}, f.bag);
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  CHECK(std::move(result).unwrap().on_panic == pkg::OnPanic::Backtrace);
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile lets a flag override the table's on-panic") {
  Fixture f;
  const pkg::ProfileTable table{
      .name = "trace",
      .settings = pkg::ProfileSettings{.on_panic = pkg::OnPanic::Backtrace,
                                       .opt_overrides = {}}};
  const std::span<const pkg::ProfileTable> tables(&table, 1);
  base::Result<BuildProfile, diag::Reported> result =
      resolve_profile(ProfileRequest{.name = "trace",
                                     .on_panic = pkg::OnPanic::Abort,
                                     .opt_overrides = {}},
                      pkg::Profiles{.tables = tables}, f.bag);
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  CHECK(std::move(result).unwrap().on_panic == pkg::OnPanic::Abort);
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile defaults the checks on, and the release turns them off") {
  Fixture f;
  base::Result<BuildProfile, diag::Reported> debug = resolve_profile(
      ProfileRequest{.opt_overrides = {}}, pkg::Profiles{}, f.bag);
  CHECK(debug.is_ok());
  if (!debug.is_ok()) {
    return;
  }
  CHECK(std::move(debug).unwrap().overflow_checks);

  base::Result<BuildProfile, diag::Reported> release =
      resolve_profile(ProfileRequest{.name = "release", .opt_overrides = {}},
                      pkg::Profiles{}, f.bag);
  CHECK(release.is_ok());
  if (!release.is_ok()) {
    return;
  }
  CHECK(!std::move(release).unwrap().overflow_checks);
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile applies a declared overflow-checks key") {
  Fixture f;
  const pkg::ProfileTable table{
      .name = "fast",
      .settings =
          pkg::ProfileSettings{.overflow_checks = false, .opt_overrides = {}}};
  const std::span<const pkg::ProfileTable> tables(&table, 1);
  base::Result<BuildProfile, diag::Reported> result =
      resolve_profile(ProfileRequest{.name = "fast", .opt_overrides = {}},
                      pkg::Profiles{.tables = tables}, f.bag);
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  CHECK(!std::move(result).unwrap().overflow_checks);
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile applies optimizer OVERRIDES") {
  Fixture f;
  constexpr opt::OptOverride OVERRIDES[] = {{opt::Feature::Dce, false}};
  base::Result<BuildProfile, diag::Reported> result = resolve_profile(
      ProfileRequest{.name = "release", .opt_overrides = OVERRIDES},
      pkg::Profiles{}, f.bag);
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  const BuildProfile profile = std::move(result).unwrap();
  CHECK_FALSE(profile.optimizations[opt::Feature::Dce]);
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile lets a flag override the checks") {
  Fixture f;
  base::Result<BuildProfile, diag::Reported> result = resolve_profile(
      ProfileRequest{
          .name = "release", .overflow_checks = true, .opt_overrides = {}},
      pkg::Profiles{}, f.bag);
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  CHECK(std::move(result).unwrap().overflow_checks);
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile backend defaults to auto for debug and llvm for release") {
  Fixture f;
  base::Result<BuildProfile, diag::Reported> debug = resolve_profile(
      ProfileRequest{.opt_overrides = {}}, pkg::Profiles{}, f.bag);
  CHECK(debug.is_ok());
  if (debug.is_ok()) {
    CHECK(std::move(debug).unwrap().backend == pkg::ProfileBackend::Auto);
  }
  base::Result<BuildProfile, diag::Reported> release =
      resolve_profile(ProfileRequest{.name = "release", .opt_overrides = {}},
                      pkg::Profiles{}, f.bag);
  CHECK(release.is_ok());
  if (release.is_ok()) {
    CHECK(std::move(release).unwrap().backend == pkg::ProfileBackend::Llvm);
  }
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile backend defaults to auto for a declared table") {
  Fixture f;
  const pkg::ProfileTable table{.name = "fast", .settings = {}};
  const std::span<const pkg::ProfileTable> tables(&table, 1);
  base::Result<BuildProfile, diag::Reported> result =
      resolve_profile(ProfileRequest{.name = "fast", .opt_overrides = {}},
                      pkg::Profiles{.tables = tables}, f.bag);
  CHECK(result.is_ok());
  if (result.is_ok()) {
    CHECK(std::move(result).unwrap().backend == pkg::ProfileBackend::Auto);
  }
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile lets a declared table override the backend") {
  Fixture f;
  const pkg::ProfileTable table{
      .name = "release",
      .settings = pkg::ProfileSettings{.backend = pkg::ProfileBackend::Direct,
                                       .opt_overrides = {}}};
  const std::span<const pkg::ProfileTable> tables(&table, 1);
  base::Result<BuildProfile, diag::Reported> result =
      resolve_profile(ProfileRequest{.name = "release", .opt_overrides = {}},
                      pkg::Profiles{.tables = tables}, f.bag);
  CHECK(result.is_ok());
  if (result.is_ok()) {
    CHECK(std::move(result).unwrap().backend == pkg::ProfileBackend::Direct);
  }
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile lets a declared table reset the release backend to auto") {
  Fixture f;
  const pkg::ProfileTable table{
      .name = "release",
      .settings = pkg::ProfileSettings{.backend = pkg::ProfileBackend::Auto,
                                       .opt_overrides = {}}};
  const std::span<const pkg::ProfileTable> tables(&table, 1);
  base::Result<BuildProfile, diag::Reported> result =
      resolve_profile(ProfileRequest{.name = "release", .opt_overrides = {}},
                      pkg::Profiles{.tables = tables}, f.bag);
  CHECK(result.is_ok());
  if (result.is_ok()) {
    CHECK(std::move(result).unwrap().backend == pkg::ProfileBackend::Auto);
  }
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile keeps the release backend when a table leaves it unset") {
  Fixture f;
  const pkg::ProfileTable table{.name = "release", .settings = {}};
  const std::span<const pkg::ProfileTable> tables(&table, 1);
  base::Result<BuildProfile, diag::Reported> result =
      resolve_profile(ProfileRequest{.name = "release", .opt_overrides = {}},
                      pkg::Profiles{.tables = tables}, f.bag);
  CHECK(result.is_ok());
  if (result.is_ok()) {
    CHECK(std::move(result).unwrap().backend == pkg::ProfileBackend::Llvm);
  }
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile lets a flag override optimize") {
  Fixture f;
  base::Result<BuildProfile, diag::Reported> result = resolve_profile(
      ProfileRequest{
          .name = "debug", .opt_level = opt::OptLevel::O3, .opt_overrides = {}},
      pkg::Profiles{}, f.bag);
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  const BuildProfile profile = std::move(result).unwrap();
  CHECK(profile.opt_level == opt::OptLevel::O3);
  CHECK(profile.optimize());
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile marks a declared debug-info level explicit") {
  Fixture f;
  const pkg::ProfileTable table{
      .name = "fast",
      .settings = pkg::ProfileSettings{.debug_info = pkg::DebugInfoLevel::Line,
                                       .opt_overrides = {}}};
  const std::span<const pkg::ProfileTable> tables(&table, 1);
  base::Result<BuildProfile, diag::Reported> result =
      resolve_profile(ProfileRequest{.name = "fast", .opt_overrides = {}},
                      pkg::Profiles{.tables = tables}, f.bag);
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  const BuildProfile profile = std::move(result).unwrap();
  CHECK(profile.debug_info == pkg::DebugInfoLevel::Line);
  CHECK(profile.debug_info_explicit);
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile lets a flag override the declared debug-info") {
  Fixture f;
  const pkg::ProfileTable table{
      .name = "fast",
      .settings = pkg::ProfileSettings{.debug_info = pkg::DebugInfoLevel::Line,
                                       .opt_overrides = {}}};
  const std::span<const pkg::ProfileTable> tables(&table, 1);
  base::Result<BuildProfile, diag::Reported> result =
      resolve_profile(ProfileRequest{.name = "fast",
                                     .debug_info = pkg::DebugInfoLevel::Full,
                                     .opt_overrides = {}},
                      pkg::Profiles{.tables = tables}, f.bag);
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  const BuildProfile profile = std::move(result).unwrap();
  CHECK(profile.debug_info == pkg::DebugInfoLevel::Full);
  CHECK(profile.debug_info_explicit);
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile keeps slots for a full debug build") {
  Fixture f;
  base::Result<BuildProfile, diag::Reported> result =
      resolve_profile(ProfileRequest{.name = "release",
                                     .debug_info = pkg::DebugInfoLevel::Full,
                                     .opt_overrides = {}},
                      pkg::Profiles{}, f.bag);
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  CHECK(!std::move(result)
             .unwrap()
             .optimizations.features[static_cast<u32>(opt::Feature::Mem2Reg)]);
  constexpr opt::OptOverride OVERRIDES[] = {{opt::Feature::Mem2Reg, true}};
  Fixture g;
  base::Result<BuildProfile, diag::Reported> overridden =
      resolve_profile(ProfileRequest{.name = "release",
                                     .debug_info = pkg::DebugInfoLevel::Full,
                                     .opt_overrides = OVERRIDES},
                      pkg::Profiles{}, g.bag);
  CHECK(overridden.is_ok());
  if (!overridden.is_ok()) {
    return;
  }
  CHECK(std::move(overridden)
            .unwrap()
            .optimizations.features[static_cast<u32>(opt::Feature::Mem2Reg)]);
}

TEST_CASE("Profile lets a flag override asserts") {
  Fixture f;
  base::Result<BuildProfile, diag::Reported> result = resolve_profile(
      ProfileRequest{.name = "release", .asserts = true, .opt_overrides = {}},
      pkg::Profiles{}, f.bag);
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  CHECK(std::move(result).unwrap().asserts);
  CHECK(!f.bag.has_errors());
}

}  // namespace pipeline
