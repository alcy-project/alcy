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

#include "config/build_config.h"
#include "diag/bag.h"
#include "diag/diagnostic.h"
#include "diag/stage.h"
#include "doctest/doctest.h"
#include "fpag/base/result.h"
#include "fpag/io/io_util.h"
#include "fpag/io/temp_dir.h"
#include "fpag/mem/arena.h"
#include "i18n/language.h"
#include "path/path.h"
#include "pipeline/diag_code.h"
#include "pipeline/profile.h"
#include "pipeline/profiler.h"
#include "pkg/profile.h"

namespace pipeline {

namespace {

struct Fixture {
  mem::Arena arena;
  diag::DiagBag bag{arena, i18n::Language::EnUs};

  Fixture() { arena.reserve(1u << 20); }
};

// Whether the bag holds a diagnostic with exactly this text.
bool has_message(const diag::DiagBag& bag, std::string_view message) {
  for (u32 i = 0; i < bag.size(); ++i) {
    const diag::Diagnostic* const diagnostic = bag.at(i);
    if (diagnostic != nullptr && diagnostic->message == message) {
      return true;
    }
  }
  return false;
}

}  // namespace

TEST_CASE("Profile defaults to the debug built-in") {
  Fixture f;
  base::Result<BuildProfile, diag::Reported> result =
      resolve_profile(ProfileRequest{}, pkg::Profiles{}, f.bag);
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  CHECK(!std::move(result).unwrap().optimize);
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile resolves the release built-in") {
  Fixture f;
  base::Result<BuildProfile, diag::Reported> result = resolve_profile(
      ProfileRequest{.name = "release"}, pkg::Profiles{}, f.bag);
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  CHECK(std::move(result).unwrap().optimize);
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile applies the keys a declared table lists") {
  Fixture f;
  const pkg::ProfileTable table{
      .name = "fast", .settings = pkg::ProfileSettings{.optimize = true}};
  const std::span<const pkg::ProfileTable> tables(&table, 1);
  base::Result<BuildProfile, diag::Reported> result = resolve_profile(
      ProfileRequest{.name = "fast"}, pkg::Profiles{.tables = tables}, f.bag);
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  CHECK(std::move(result).unwrap().optimize);
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile lets a table override a built-in key") {
  Fixture f;
  const pkg::ProfileTable table{
      .name = "debug", .settings = pkg::ProfileSettings{.optimize = true}};
  const std::span<const pkg::ProfileTable> tables(&table, 1);
  base::Result<BuildProfile, diag::Reported> result = resolve_profile(
      ProfileRequest{.name = "debug"}, pkg::Profiles{.tables = tables}, f.bag);
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  CHECK(std::move(result).unwrap().optimize);
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile keeps a built-in key a table leaves unset") {
  Fixture f;
  const pkg::ProfileTable table{.name = "release", .settings = {}};
  const std::span<const pkg::ProfileTable> tables(&table, 1);
  base::Result<BuildProfile, diag::Reported> result =
      resolve_profile(ProfileRequest{.name = "release"},
                      pkg::Profiles{.tables = tables}, f.bag);
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  CHECK(std::move(result).unwrap().optimize);
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile does not inherit the release keys") {
  Fixture f;
  const pkg::ProfileTable table{.name = "fast", .settings = {}};
  const std::span<const pkg::ProfileTable> tables(&table, 1);
  base::Result<BuildProfile, diag::Reported> result = resolve_profile(
      ProfileRequest{.name = "fast"}, pkg::Profiles{.tables = tables}, f.bag);
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  CHECK(!std::move(result).unwrap().optimize);
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile refuses a name nothing declares") {
  Fixture f;
  CHECK(resolve_profile(ProfileRequest{.name = "nope"}, pkg::Profiles{}, f.bag)
            .is_err());
  CHECK(has_message(f.bag,
                    "Unknown profile 'nope'; the built-in profiles are debug "
                    "and release, and .alcy/profile.toml defines the rest"));
}

TEST_CASE("Profile aborts a panic unless told otherwise") {
  Fixture f;
  base::Result<BuildProfile, diag::Reported> result =
      resolve_profile(ProfileRequest{}, pkg::Profiles{}, f.bag);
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
      .settings = pkg::ProfileSettings{.on_panic = pkg::OnPanic::Backtrace}};
  const std::span<const pkg::ProfileTable> tables(&table, 1);
  base::Result<BuildProfile, diag::Reported> result = resolve_profile(
      ProfileRequest{.name = "trace"}, pkg::Profiles{.tables = tables}, f.bag);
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
      .settings = pkg::ProfileSettings{.on_panic = pkg::OnPanic::Backtrace}};
  const std::span<const pkg::ProfileTable> tables(&table, 1);
  base::Result<BuildProfile, diag::Reported> result = resolve_profile(
      ProfileRequest{.name = "trace", .on_panic = pkg::OnPanic::Abort},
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
  base::Result<BuildProfile, diag::Reported> debug =
      resolve_profile(ProfileRequest{}, pkg::Profiles{}, f.bag);
  CHECK(debug.is_ok());
  if (!debug.is_ok()) {
    return;
  }
  CHECK(std::move(debug).unwrap().overflow_checks);

  base::Result<BuildProfile, diag::Reported> release = resolve_profile(
      ProfileRequest{.name = "release"}, pkg::Profiles{}, f.bag);
  CHECK(release.is_ok());
  if (!release.is_ok()) {
    return;
  }
  CHECK(!std::move(release).unwrap().overflow_checks);
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile carries a profiler's frame-pointer request") {
  Fixture f;
  base::Result<BuildProfile, diag::Reported> plain =
      resolve_profile(ProfileRequest{}, pkg::Profiles{}, f.bag);
  CHECK(plain.is_ok());
  if (plain.is_ok()) {
    CHECK(!std::move(plain).unwrap().frame_pointers);
  }
  base::Result<BuildProfile, diag::Reported> profiled = resolve_profile(
      ProfileRequest{.frame_pointers = true}, pkg::Profiles{}, f.bag);
  CHECK(profiled.is_ok());
  if (profiled.is_ok()) {
    CHECK(std::move(profiled).unwrap().frame_pointers);
  }
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile applies a declared overflow-checks key") {
  Fixture f;
  const pkg::ProfileTable table{
      .name = "fast",
      .settings = pkg::ProfileSettings{.overflow_checks = false}};
  const std::span<const pkg::ProfileTable> tables(&table, 1);
  base::Result<BuildProfile, diag::Reported> result = resolve_profile(
      ProfileRequest{.name = "fast"}, pkg::Profiles{.tables = tables}, f.bag);
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  CHECK(!std::move(result).unwrap().overflow_checks);
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile lets a flag override the checks") {
  Fixture f;
  base::Result<BuildProfile, diag::Reported> result = resolve_profile(
      ProfileRequest{.name = "release", .overflow_checks = true},
      pkg::Profiles{}, f.bag);
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  CHECK(std::move(result).unwrap().overflow_checks);
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Profile lets a flag override optimize") {
  Fixture f;
  base::Result<BuildProfile, diag::Reported> result =
      resolve_profile(ProfileRequest{.name = "debug", .optimize = true},
                      pkg::Profiles{}, f.bag);
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  CHECK(std::move(result).unwrap().optimize);
  CHECK(!f.bag.has_errors());
}

TEST_CASE("A memory capture without a record is refused") {
  Fixture f;
  io::TempDir dir = io::TempDir::create_unique("alcy_empty_memory_");
  CHECK(dir.write_file("memory.raw", ""));
  base::Result<path::Path, path::PathError> out =
      path::Path::from_native(dir.path());
  if (out.is_err()) {
    return;
  }
  const base::Result<void, diag::Reported> written =
      write_memory_bundle(std::move(out).unwrap(), "probe", 1, f.bag);
  CHECK(written.is_err());
  const diag::Diagnostic* const only = f.bag.at(0);
  CHECK(only != nullptr);
  if (only != nullptr) {
    CHECK(only->code ==
          diag::Code{diag::Stage::Pipeline,
                     static_cast<u8>(DiagCode::ProfileConversionFailed)});
  }
}

TEST_CASE("A memory bundle scales the sampled totals") {
  Fixture f;
  io::TempDir dir = io::TempDir::create_unique("alcy_scaled_memory_");
  std::string raw;
  for (const u64 value : {u64{1024}, u64{2}}) {
    for (usize i = 0; i < 8; ++i) {
      raw.push_back(static_cast<char>((value >> (i * 8)) & 0xff));
    }
  }
  CHECK(dir.write_file("memory.raw", raw));
  base::Result<path::Path, path::PathError> out =
      path::Path::from_native(dir.path());
  if (out.is_err()) {
    return;
  }
  const base::Result<void, diag::Reported> written =
      write_memory_bundle(std::move(out).unwrap(), "probe", 4, f.bag);
  CHECK(written.is_ok());
  const std::optional<std::string> folded =
      io::read_file(dir.join("memory.folded"));
  CHECK(folded.has_value());
  if (folded.has_value()) {
    CHECK(*folded == "allocation 4096\n");
  }
}

TEST_CASE("A CPU capture carries the program arguments once") {
  Fixture f;
  base::Result<path::Path, path::PathError> out =
      path::Path::from_native(BUNDLE_CURRENT_DIR);
  if (out.is_err()) {
    return;
  }
  const std::string_view program_args[] = {"first", "second"};
  const ExecutionProfile request{.out_dir = std::move(out).unwrap(),
                                 .target_name = "probe",
                                 .exe_path = "/probe",
                                 .args = program_args};
  base::Result<ProfileCommand, diag::Reported> command =
      cpu_command(request, f.bag);
  if (command.is_err()) {
    CHECK(has_message(f.bag,
                      "Execution profiling is not available on this host"));
    return;
  }
  const std::vector<std::string> argv = std::move(command).unwrap().argv;
  CHECK(std::count(argv.begin(), argv.end(), "first") == 1);
  CHECK(std::count(argv.begin(), argv.end(), "second") == 1);
}

TEST_CASE("A CPU capture refuses a missing host profiler") {
#if !BUILD_FLAG(IS_OS_WIN)
  Fixture f;
  base::Result<path::Path, path::PathError> out =
      path::Path::from_native(BUNDLE_CURRENT_DIR);
  if (out.is_err()) {
    return;
  }
  const char* const saved = std::getenv("PATH");
  const std::string saved_path = saved == nullptr ? "" : saved;
  ::setenv("PATH", "/nonexistent", 1);
  const ExecutionProfile request{.out_dir = std::move(out).unwrap(),
                                 .target_name = "probe",
                                 .exe_path = "/probe",
                                 .args = {}};
  const base::Result<ProfileCommand, diag::Reported> command =
      cpu_command(request, f.bag);
  ::setenv("PATH", saved_path.c_str(), 1);
  CHECK(command.is_err());
  CHECK(
      has_message(f.bag, "Execution profiling is not available on this host"));
#endif
}

}  // namespace pipeline
