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

#include "codegen/backend.h"
#include "codegen/capability.h"
#include "codegen/target.h"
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
#include "pipeline/spawn.h"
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

bool has_message_containing(const diag::DiagBag& bag, std::string_view needle) {
  for (u32 i = 0; i < bag.size(); ++i) {
    const diag::Diagnostic* const diagnostic = bag.at(i);
    if (diagnostic != nullptr &&
        diagnostic->message.find(needle) != std::string::npos) {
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

base::Result<path::Path, path::PathError> bundle_dir(const io::TempDir& dir) {
  return path::Path::from_native(dir.path());
}

#if !BUILD_FLAG(IS_OS_WIN)
#include <sys/stat.h>

constexpr const char* FAKE_PERF_SCRIPT =
    "#!/bin/sh\n"
    "if [ \"$1\" = \"script\" ]; then\n"
    "  printf 'app 1 [000] 1.0: cycles:\\n'\n"
    "  printf '        leaf (/tmp/app)\\n'\n"
    "  printf '        main (/tmp/app)\\n'\n"
    "  printf '\\n'\n"
    "fi\n"
    "exit 0\n";

class PathGuard {
 public:
  PathGuard()
      : saved_(std::getenv("PATH") == nullptr ? "" : std::getenv("PATH")) {}
  ~PathGuard() { ::setenv("PATH", saved_.c_str(), 1); }

  void set(std::string_view value) {
    ::setenv("PATH", std::string(value).c_str(), 1);
  }

 private:
  std::string saved_;
};

bool write_fake_tool(io::TempDir& dir,
                     std::string_view name,
                     std::string_view script) {
  if (!dir.make_dir("bin")) {
    return false;
  }
  const std::string path = dir.join(std::string("bin/") + std::string(name));
  const std::string bytes(script);
  if (!io::write_file(
          std::span<const u8>(reinterpret_cast<const u8*>(bytes.data()),
                              bytes.size()),
          path)) {
    return false;
  }
  return chmod(path.c_str(), 0755) == 0;
}

#endif

TEST_CASE("Profile resolution carries every profiler key") {
  Fixture f;
  base::Result<BuildProfile, diag::Reported> result =
      resolve_profile(ProfileRequest{.name = "release",
                                     .on_panic = pkg::OnPanic::Backtrace,
                                     .overflow_checks = false,
                                     .frame_pointers = true,
                                     .memory_profiler = true,
                                     .memory_sample_rate = 4,
                                     .memory_profile_captures_stdout = true},
                      pkg::Profiles{}, f.bag);
  CHECK(result.is_ok());
  if (result.is_err()) {
    return;
  }
  const BuildProfile profile = std::move(result).unwrap();
  CHECK(profile.on_panic == pkg::OnPanic::Backtrace);
  CHECK(profile.frame_pointers);
  CHECK(profile.memory_profiler);
  CHECK(profile.memory_sample_rate == 4);
  CHECK(profile.memory_profile_captures_stdout);
  CHECK(!profile.overflow_checks);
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
                                 .args = program_args,
                                 .memory_raw_path = {}};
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
                                 .args = {},
                                 .memory_raw_path = {}};
  const base::Result<ProfileCommand, diag::Reported> command =
      cpu_command(request, f.bag);
  ::setenv("PATH", saved_path.c_str(), 1);
  CHECK(command.is_err());
  CHECK(
      has_message(f.bag, "Execution profiling is not available on this host"));
#endif
}

TEST_CASE("A CPU capture writes folded stacks, pprof and a flamegraph") {
#if !BUILD_FLAG(IS_OS_WIN)
  Fixture f;
  io::TempDir dir = io::TempDir::create_unique("alcy_cpu_bundle_");
  if (!write_fake_tool(dir, "perf", FAKE_PERF_SCRIPT)) {
    return;
  }
  PathGuard path;
  path.set(std::string(dir.path()) + "/bin");
  base::Result<path::Path, path::PathError> out = bundle_dir(dir);
  if (out.is_err()) {
    return;
  }
  const ExecutionProfile request{.out_dir = std::move(out).unwrap(),
                                 .target_name = "probe",
                                 .exe_path = "/probe",
                                 .args = {},
                                 .memory_raw_path = {}};
  base::Result<ProfileCommand, diag::Reported> command =
      cpu_command(request, f.bag);
  if (command.is_err()) {
    return;
  }
  const ProfileCommand capture = std::move(command).unwrap();
  CHECK(capture.argv.front() == "perf");
  const base::Result<void, diag::Reported> written =
      write_cpu_bundle(request, capture, f.bag);
  CHECK(written.is_ok());
  const std::optional<std::string> folded =
      io::read_file(dir.join("cpu.folded"));
  CHECK(folded.has_value());
  if (folded.has_value()) {
    CHECK(folded->find("main;leaf") != std::string::npos);
  }
  CHECK(io::read_file(dir.join("cpu.pb")).size() > 0);
  CHECK(io::read_file(dir.join("cpu.svg")).find("<svg") != std::string::npos);
#endif
}

TEST_CASE("An empty CPU capture is refused and its files are discarded") {
#if !BUILD_FLAG(IS_OS_WIN)
  Fixture f;
  io::TempDir dir = io::TempDir::create_unique("alcy_empty_cpu_");
  if (!write_fake_tool(dir, "perf", "#!/bin/sh\nexit 0\n")) {
    return;
  }
  PathGuard path;
  path.set(std::string(dir.path()) + "/bin");
  base::Result<path::Path, path::PathError> out = bundle_dir(dir);
  if (out.is_err()) {
    return;
  }
  const ExecutionProfile request{.out_dir = std::move(out).unwrap(),
                                 .target_name = "probe",
                                 .exe_path = "/probe",
                                 .args = {},
                                 .memory_raw_path = {}};
  base::Result<ProfileCommand, diag::Reported> command =
      cpu_command(request, f.bag);
  if (command.is_err()) {
    return;
  }
  CHECK(write_cpu_bundle(request, std::move(command).unwrap(), f.bag).is_err());
  CHECK(!io::is_file(dir.join("cpu.folded")));
  CHECK(has_message(f.bag, "The execution profile could not be converted"));
#endif
}

TEST_CASE("Bundle preparation creates and refuses directories") {
  Fixture f;
  io::TempDir dir = io::TempDir::create_unique("alcy_bundle_dir_");
  CHECK(dir.write_file("blocker", ""));
  base::Result<path::Path, path::PathError> made =
      path::Path::from_native(dir.join("nested/out"));
  if (made.is_ok()) {
    CHECK(prepare_bundle(std::move(made).unwrap(), f.bag).is_ok());
  }
  base::Result<path::Path, path::PathError> blocked =
      path::Path::from_native(dir.join("blocker/out"));
  if (blocked.is_ok()) {
    CHECK(prepare_bundle(std::move(blocked).unwrap(), f.bag).is_err());
    const diag::Diagnostic* failure = f.bag.at(0);
    CHECK(failure != nullptr);
    if (failure != nullptr) {
      CHECK(failure->message.find("Cannot create the profile directory") !=
            std::string::npos);
    }
  }
}

TEST_CASE("A wasm CPU capture needs an interpreter and writes a shim") {
#if !BUILD_FLAG(IS_OS_WIN)
  Fixture f;
  io::TempDir dir = io::TempDir::create_unique("alcy_wasm_cpu_");
  base::Result<path::Path, path::PathError> out = bundle_dir(dir);
  if (out.is_err()) {
    return;
  }
  const ExecutionProfile request{.out_dir = std::move(out).unwrap(),
                                 .target_name = "probe",
                                 .exe_path = "/probe",
                                 .target_is_wasm = true,
                                 .args = {},
                                 .memory_raw_path = {}};
  PathGuard path;
  path.set("/nonexistent");
  CHECK(cpu_command(request, f.bag).is_err());
  CHECK(has_message(
      f.bag,
      "Neither node nor bun is on PATH, so a wasm program cannot be run"));
  if (!write_fake_tool(dir, "node", "#!/bin/sh\nexit 0\n")) {
    return;
  }
  path.set(std::string(dir.path()) + "/bin");
  base::Result<ProfileCommand, diag::Reported> command =
      cpu_command(request, f.bag);
  CHECK(command.is_ok());
  if (command.is_ok()) {
    CHECK(std::move(command).unwrap().argv.front() == "node");
    CHECK(io::is_file(dir.join("wasm_run.mjs")));
  }
#endif
}

TEST_CASE("A CPU failure still leaves memory reports") {
#if !BUILD_FLAG(IS_OS_WIN)
  Fixture f;
  io::TempDir dir = io::TempDir::create_unique("alcy_both_reports_");
  if (!write_fake_tool(dir, "perf", "#!/bin/sh\nexit 0\n")) {
    return;
  }
  PathGuard path;
  path.set(std::string(dir.path()) + "/bin");
  std::string raw;
  for (const u64 value : {u64{16}, u64{1}}) {
    for (usize i = 0; i < 8; ++i) {
      raw.push_back(static_cast<char>((value >> (i * 8)) & 0xff));
    }
  }
  CHECK(dir.write_file("memory.raw", raw));
  base::Result<path::Path, path::PathError> out = bundle_dir(dir);
  if (out.is_err()) {
    return;
  }
  const ExecutionProfile profile{.out_dir = std::move(out).unwrap(),
                                 .target_name = "probe",
                                 .exe_path = "/probe",
                                 .args = {},
                                 .memory_raw_path = {}};
  base::Result<ProfileCommand, diag::Reported> command =
      cpu_command(profile, f.bag);
  if (command.is_err()) {
    return;
  }
  CHECK(write_profile_bundles(
            ProfileBundleRequest{
                .profile = profile,
                .capture = std::move(command).unwrap(),
                .out_dir = path::Path::from_native(dir.path()).unwrap(),
                .target_name = "probe",
                .memory = true},
            f.bag)
            .is_err());
  CHECK(io::is_file(dir.join("memory.pb")));
#endif
}

TEST_CASE("A profiled spawn writes its raw record") {
#if !BUILD_FLAG(IS_OS_WIN) && !BUILD_FLAG(IS_OS_ASMJS)
  Fixture f;
  io::TempDir dir = io::TempDir::create_unique("alcy_profile_spawn_");
  const std::string raw = dir.join("memory.raw");
  const std::vector<std::string> argv = {"/bin/sh", "-c", "printf ab >&3"};
  CHECK(run_command_profiled(argv, raw).is_ok());
  CHECK(io::read_file(raw) == "ab");
  CHECK(run_command_profiled({}, raw).is_err());
#endif
}

TEST_CASE("Memory capability follows the target and backend") {
  const codegen::Target host = codegen::host_target();
  // The raw memory record is a host descriptor: no Windows host and no
  // wasm host can open one, even with the LLVM backend selected.
  const bool host_has_record =
      !BUILD_FLAG(IS_OS_WIN) && !BUILD_FLAG(IS_OS_ASMJS);
  CHECK(codegen::supports_memory_profile(host, codegen::Backend::Llvm, false,
                                         false) == host_has_record);
  CHECK(!codegen::supports_memory_profile(host, codegen::Backend::Direct, false,
                                          false));
  CHECK(!codegen::supports_memory_profile(host, std::nullopt, true, false));
  CHECK(!codegen::supports_memory_profile(host, std::nullopt, false, true));
  const auto wasm = codegen::target_from_name("wasm32-unknown-emscripten");
  if (wasm.has_value()) {
    CHECK(!codegen::supports_memory_profile(*wasm, std::nullopt, false, false));
  }
}

TEST_CASE("A wasm CPU bundle converts a cpuprofile") {
  Fixture f;
  io::TempDir dir = io::TempDir::create_unique("alcy_wasm_bundle_");
  base::Result<path::Path, path::PathError> out = bundle_dir(dir);
  if (out.is_err()) {
    return;
  }
  const ExecutionProfile request{.out_dir = std::move(out).unwrap(),
                                 .target_name = "probe",
                                 .exe_path = "/probe",
                                 .target_is_wasm = true,
                                 .args = {},
                                 .memory_raw_path = {}};
  const ProfileCommand command{.argv = {},
                               .raw_path = dir.join("profile.cpuprofile")};
  constexpr std::string_view kProfile =
      R"({"nodes":[{"id":1,"callFrame":{"functionName":"main","url":"app.js"},"children":[]}],"startTime":0,"endTime":1,"samples":[1,1]})";
  CHECK(dir.write_file("profile.cpuprofile", kProfile));
  CHECK(write_cpu_bundle(request, command, f.bag).is_ok());
  CHECK(io::read_file(dir.join("cpu.folded")).find("main") !=
        std::string::npos);

  CHECK(dir.write_file("profile.cpuprofile", "not json"));
  CHECK(write_cpu_bundle(request, command, f.bag).is_err());
  CHECK(has_message(f.bag, "The execution profile could not be converted"));
}

TEST_CASE("Bundle writes report their failures") {
  Fixture f;
  io::TempDir dir = io::TempDir::create_unique("alcy_bundle_failures_");
  std::string raw;
  for (const u64 value : {u64{8}, u64{1}}) {
    for (usize i = 0; i < 8; ++i) {
      raw.push_back(static_cast<char>((value >> (i * 8)) & 0xff));
    }
  }
  CHECK(dir.write_file("memory.raw", raw));
  CHECK(dir.make_dir("memory.pb"));
  base::Result<path::Path, path::PathError> out = bundle_dir(dir);
  if (out.is_err()) {
    return;
  }
  CHECK(
      write_memory_bundle(std::move(out).unwrap(), "probe", 2, f.bag).is_err());
  CHECK(has_message_containing(
      f.bag, "The converted execution profile could not be written"));
}

TEST_CASE("A memory-only profile writes its bundle") {
  Fixture f;
  io::TempDir dir = io::TempDir::create_unique("alcy_memory_only_");
  std::string raw;
  for (const u64 value : {u64{32}, u64{2}}) {
    for (usize i = 0; i < 8; ++i) {
      raw.push_back(static_cast<char>((value >> (i * 8)) & 0xff));
    }
  }
  CHECK(dir.write_file("memory.raw", raw));
  base::Result<path::Path, path::PathError> out = bundle_dir(dir);
  if (out.is_err()) {
    return;
  }
  CHECK(write_profile_bundles(
            ProfileBundleRequest{.profile = std::nullopt,
                                 .capture = std::nullopt,
                                 .out_dir = std::move(out).unwrap(),
                                 .target_name = "probe",
                                 .memory = true},
            f.bag)
            .is_ok());
  CHECK(io::read_file(dir.join("memory.folded")) == "allocation 32\n");
}

TEST_CASE("A CPU capture refuses a directory it cannot create") {
#if !BUILD_FLAG(IS_OS_WIN)
  Fixture f;
  io::TempDir dir = io::TempDir::create_unique("alcy_cpu_dir_fail_");
  CHECK(dir.write_file("blocker", ""));
  base::Result<path::Path, path::PathError> out =
      path::Path::from_native(dir.join("blocker/out"));
  if (out.is_err()) {
    return;
  }
  const ExecutionProfile request{.out_dir = std::move(out).unwrap(),
                                 .target_name = "probe",
                                 .exe_path = "/probe",
                                 .args = {},
                                 .memory_raw_path = {}};
  CHECK(cpu_command(request, f.bag).is_err());
  CHECK(has_message_containing(f.bag, "Cannot create the profile directory"));
#endif
}

TEST_CASE("A wasm CPU capture refuses an unwritable shim") {
#if !BUILD_FLAG(IS_OS_WIN)
  Fixture f;
  io::TempDir dir = io::TempDir::create_unique("alcy_shim_fail_");
  CHECK(dir.make_dir("wasm_run.mjs"));
  if (!write_fake_tool(dir, "node", "#!/bin/sh\nexit 0\n")) {
    return;
  }
  PathGuard path;
  path.set(std::string(dir.path()) + "/bin");
  base::Result<path::Path, path::PathError> out = bundle_dir(dir);
  if (out.is_err()) {
    return;
  }
  const ExecutionProfile request{.out_dir = std::move(out).unwrap(),
                                 .target_name = "probe",
                                 .exe_path = "/probe",
                                 .target_is_wasm = true,
                                 .args = {},
                                 .memory_raw_path = {}};
  CHECK(cpu_command(request, f.bag).is_err());
  CHECK(
      has_message_containing(f.bag, "The WASI run shim could not be written"));
#endif
}

}  // namespace pipeline
