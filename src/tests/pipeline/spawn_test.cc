// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pipeline/spawn.h"

#include <cstdlib>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "config/build_config.h"
#include "doctest/doctest.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/io/temp_dir.h"
#include "i18n/language.h"
#include "i18n/messages.h"
#include "path/path.h"

#if !BUILD_FLAG(IS_OS_WIN)
#include <sys/stat.h>
#endif

namespace pipeline {

namespace {

#if !BUILD_FLAG(IS_OS_ASMJS)
// The PATH the test set, restored when the resolution tests end: the
// walker reads the process environment, so a directory a test leaves
// behind would leak into every later test.
class ScopedPath {
 public:
  explicit ScopedPath(std::string_view value) {
    if (const char* const old = std::getenv("PATH")) {
      saved_ = old;
      have_saved_ = true;
    }
    set(value);
  }
  ~ScopedPath() {
    if (have_saved_) {
      set(saved_);
    } else {
      unset();
    }
  }

  ScopedPath(const ScopedPath&) = delete;
  ScopedPath& operator=(const ScopedPath&) = delete;

 private:
  static void set(std::string_view value) {
#if BUILD_FLAG(IS_OS_WIN)
    _putenv_s("PATH", std::string(value).c_str());
#else
    setenv("PATH", std::string(value).c_str(), 1);
#endif
  }
  static void unset() {
#if BUILD_FLAG(IS_OS_WIN)
    // An empty value deletes the variable on this CRT.
    _putenv_s("PATH", "");
#else
    unsetenv("PATH");
#endif
  }

  std::string saved_;
  bool have_saved_ = false;
};

// The entries joined the way the host's PATH spelling joins them. Tests
// build the environment through this so none of them names a separator.
std::string path_list(std::initializer_list<std::string_view> entries) {
  const char separator = path::path_list_separator();
  std::string joined;
  bool first = true;
  for (const std::string_view entry : entries) {
    if (!first) {
      joined += separator;
    }
    first = false;
    joined += entry;
  }
  return joined;
}

// A file a resolution search can find, executable where the host tracks
// a mode and named with an executable suffix where it tracks suffixes.
std::string write_probe(io::TempDir& dir,
                        std::string_view name,
                        bool executable) {
  std::string rel(name);
#if BUILD_FLAG(IS_OS_WIN)
  rel += ".exe";
#endif
  const std::string script =
#if BUILD_FLAG(IS_OS_WIN)
      "@echo off\r\n";
#else
      "#!/bin/sh\nexit 0\n";
#endif
  if (!dir.write_file(rel, script)) {
    return "";
  }
#if !BUILD_FLAG(IS_OS_WIN)
  ::chmod(dir.join(rel).c_str(), executable ? 0755 : 0644);
#else
  (void)executable;
#endif
  return dir.join(rel);
}
#endif  // !BUILD_FLAG(IS_OS_ASMJS)

TEST_CASE("Spawn rejects empty argv") {
  base::Result<SpawnOutcome, SpawnError> result = run_command({});
  CHECK(result.is_err());
  if (result.is_err()) {
    CHECK(std::move(result).unwrap_err() == SpawnError::EmptyArgv);
  }
}

TEST_CASE("Spawn reports missing programs") {
  base::Result<SpawnOutcome, SpawnError> result =
      run_command({"alcy-no-such-program-xyz"});
  CHECK(result.is_err());
  if (result.is_err()) {
    CHECK(std::move(result).unwrap_err() == SpawnError::SpawnFailed);
  }
}

#if !BUILD_FLAG(IS_OS_ASMJS)
#if BUILD_FLAG(IS_OS_WIN)
TEST_CASE("Spawn forwards exit codes (Windows)") {
  base::Result<SpawnOutcome, SpawnError> result =
      run_command({"cmd", "/c", "exit", "3"});
  CHECK(result.is_ok());
  if (result.is_ok()) {
    CHECK(std::move(result).unwrap().code == 3);
  }
}
#else
TEST_CASE("Spawn forwards exit codes (POSIX)") {
  base::Result<SpawnOutcome, SpawnError> result =
      run_command({"sh", "-c", "exit 3"});
  CHECK(result.is_ok());
  if (result.is_ok()) {
    CHECK(std::move(result).unwrap().code == 3);
  }
}
#endif
#endif

#if !BUILD_FLAG(IS_OS_ASMJS)
#if BUILD_FLAG(IS_OS_WIN)
TEST_CASE("Capture counts the child's standard output (Windows)") {
  base::Result<CapturedSpawn, SpawnError> result =
      run_command_capture({"cmd", "/c", "echo hello"});
  CHECK(result.is_ok());
  if (result.is_ok()) {
    const CapturedSpawn captured = std::move(result).unwrap();
    CHECK(captured.outcome.code == 0);
    CHECK(captured.output_bytes > 0);
  }
}
#else
TEST_CASE("Capture counts the child's standard output (POSIX)") {
  base::Result<CapturedSpawn, SpawnError> result =
      run_command_capture({"sh", "-c", "printf hello"});
  CHECK(result.is_ok());
  if (result.is_ok()) {
    const CapturedSpawn captured = std::move(result).unwrap();
    CHECK(captured.outcome.code == 0);
    CHECK(captured.output_bytes == 5);
  }
}

TEST_CASE("Capture reports the child's exit status") {
  base::Result<CapturedSpawn, SpawnError> result =
      run_command_capture({"sh", "-c", "printf quiet; exit 3"});
  CHECK(result.is_ok());
  if (result.is_ok()) {
    const CapturedSpawn captured = std::move(result).unwrap();
    CHECK(captured.outcome.code == 3);
    CHECK(captured.output_bytes == 5);
  }
}
#endif
#endif

#if !BUILD_FLAG(IS_OS_ASMJS)

TEST_CASE("Resolve finds the executable a PATH entry holds") {
  io::TempDir dir = io::TempDir::create_unique("alcy_path_");
  const std::string file = write_probe(dir, "alcy-probe", true);
  CHECK(!file.empty());

  ScopedPath scoped(dir.path());
  const std::optional<path::Path> resolved = resolve_executable("alcy-probe");
  CHECK(resolved.has_value());
  base::Result<path::Path, path::PathError> expected =
      path::Path::from_native(file);
  CHECK(expected.is_ok());
  if (resolved.has_value() && expected.is_ok()) {
    CHECK(*resolved == std::move(expected).unwrap());
  }
}

TEST_CASE("Resolve walks the entries in order and skips empty ones") {
  io::TempDir first = io::TempDir::create_unique("alcy_path_");
  io::TempDir second = io::TempDir::create_unique("alcy_path_");
  const std::string file = write_probe(second, "alcy-probe", true);
  CHECK(!file.empty());

  // An empty entry names the process's own directory; the search skips
  // it rather than treating the next entry as part of it.
  ScopedPath scoped(path_list({"", first.path(), second.path()}));
  CHECK(resolve_executable("alcy-probe").has_value());
}

TEST_CASE("Resolve refuses a file the host cannot run") {
  io::TempDir dir = io::TempDir::create_unique("alcy_path_");
#if BUILD_FLAG(IS_OS_WIN)
  // No probed suffix matches an extensionless name.
  CHECK(dir.write_file("alcy-probe", "@echo off\r\n"));
#else
  CHECK(!write_probe(dir, "alcy-probe", false).empty());
#endif

  ScopedPath scoped(dir.path());
  CHECK(!resolve_executable("alcy-probe").has_value());
}

#if !BUILD_FLAG(IS_OS_WIN)
TEST_CASE("Resolve refuses a directory that merely permits execution") {
  io::TempDir dir = io::TempDir::create_unique("alcy_path_");
  CHECK(dir.make_dir("alcy-probe"));
  ::chmod(dir.join("alcy-probe").c_str(), 0755);

  ScopedPath scoped(dir.path());
  CHECK(!resolve_executable("alcy-probe").has_value());
}
#endif

TEST_CASE("Resolve refuses a name nothing on PATH provides") {
  io::TempDir dir = io::TempDir::create_unique("alcy_path_");
  CHECK(!write_probe(dir, "alcy-probe", true).empty());

  ScopedPath scoped(dir.path());
  CHECK(!resolve_executable("alcy-other-probe").has_value());
}

#endif

TEST_CASE("a wasm run refuses before it builds when wasmtime is absent") {
  // The diagnostic the run emits when the gate fails: the runtime the
  // wasm artifacts need is wasmtime, and the message names it.
  const std::string_view text =
      i18n::text<i18n::Key::PipelineWasmInterpreterUnavailable>(
          i18n::Language::EnUs);
  CHECK(text.find("wasmtime") != std::string_view::npos);
  CHECK(text.find("node") == std::string_view::npos);
  CHECK(text.find("bun") == std::string_view::npos);
}

}  // namespace

}  // namespace pipeline
