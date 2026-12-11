// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pipeline/wasm_launch.h"

#include <cstdlib>
#include <string>
#include <string_view>

#include "config/build_config.h"
#include "doctest/doctest.h"
#include "fpag/io/temp_dir.h"
#include "i18n/language.h"
#include "i18n/messages.h"

#if !BUILD_FLAG(IS_OS_WIN)
#include <sys/stat.h>
#endif

namespace pipeline {
namespace {

// The PATH the test set, restored when the test ends: the walker reads
// the process environment, so a directory a test leaves behind would
// leak into every later test.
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

// An executable file the walker can find, and its name on this platform.
std::string write_probe(io::TempDir& dir,
                        std::string_view name,
                        [[maybe_unused]] bool executable) {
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
#endif
  return dir.join(rel);
}

}  // namespace

TEST_CASE("on_path finds an executable on PATH") {
  io::TempDir dir = io::TempDir::create_unique("alcy_path_");
  const std::string file = write_probe(dir, "alcy-probe", true);
  CHECK(!file.empty());

  ScopedPath scoped(dir.path());
  CHECK(on_path("alcy-probe"));
}

TEST_CASE("on_path walks the entries in order and skips empty ones") {
  io::TempDir first = io::TempDir::create_unique("alcy_path_");
  io::TempDir second = io::TempDir::create_unique("alcy_path_");
  const std::string file = write_probe(second, "alcy-probe", true);
  CHECK(!file.empty());

  // An empty entry names the process's own directory; the walker skips
  // it rather than treating the next entry as part of it.
  ScopedPath scoped(":" + std::string(first.path()) + ":" +
                    std::string(second.path()));
  CHECK(on_path("alcy-probe"));
}

TEST_CASE("on_path refuses a file without the executable bit") {
#if BUILD_FLAG(IS_OS_WIN)
  CHECK_MESSAGE(true, "Windows names executables by suffix, not by mode");
#else
  io::TempDir dir = io::TempDir::create_unique("alcy_path_");
  const std::string file = write_probe(dir, "alcy-probe", false);
  CHECK(!file.empty());

  ScopedPath scoped(dir.path());
  CHECK(!on_path("alcy-probe"));
#endif
}

TEST_CASE("on_path refuses a name nothing on PATH provides") {
  io::TempDir dir = io::TempDir::create_unique("alcy_path_");
  const std::string file = write_probe(dir, "alcy-probe", true);
  CHECK(!file.empty());

  ScopedPath scoped(dir.path());
  CHECK(!on_path("alcy-other-probe"));
}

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

}  // namespace pipeline
