// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pipeline/profiler.h"

#include <cstdint>
#include <cstdlib>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "config/build_config.h"
#include "diag/bag.h"
#include "diag/span.h"
#include "fpag/io/io_util.h"
#include "i18n/messages.h"
#include "pipeline/diag_code.h"

namespace pipeline {

std::optional<ProfilerKind> profiler_from_name(std::string_view name) {
  if (name == "off") {
    return ProfilerKind::Off;
  }
  if (name == "native") {
    return ProfilerKind::Native;
  }
  if (name == "wasm") {
    return ProfilerKind::Wasm;
  }
  return std::nullopt;
}

std::string_view profiler_name(ProfilerKind kind) {
  switch (kind) {
    case ProfilerKind::Off: return "off";
    case ProfilerKind::Native: return "native";
    case ProfilerKind::Wasm: return "wasm";
  }
  return "off";
}

// The generated translation unit owns the shim's bytes.
extern const u8 K_ALCY_WASM_SHIM[];
extern const u64 K_ALCY_WASM_SHIM_LEN;

namespace {

std::optional<std::string> find_interpreter() {
  const char* const path_env = std::getenv("PATH");
  if (path_env == nullptr) {
    return std::nullopt;
  }
  const char separator = BUILD_FLAG(IS_OS_WIN) ? ';' : ':';
  for (const std::string_view candidate : {"node", "bun"}) {
    std::string_view remaining(path_env);
    while (!remaining.empty()) {
      const usize end = remaining.find(separator);
      const std::string_view entry = remaining.substr(0, end);
      if (!entry.empty()) {
        const std::string file =
            std::string(entry) + "/" + std::string(candidate);
        if (io::is_file(file)) {
          return std::string(candidate);
        }
      }
      if (end == std::string_view::npos) {
        break;
      }
      remaining.remove_prefix(end + 1);
    }
  }
  return std::nullopt;
}

bool create_bundle_dir(std::string_view dir) {
  for (usize i = 1; i < dir.size(); ++i) {
    if (dir[i] != '/') {
      continue;
    }
    const std::string_view prefix = dir.substr(0, i);
    // A drive root is not a directory to create.
    if (!prefix.empty() && prefix.back() == ':') {
      continue;
    }
    if (!io::create_directory(std::string(prefix), true)) {
      return false;
    }
  }
  return io::create_directory(std::string(dir), true);
}

}  // namespace

base::Result<ProfileCommand, diag::Reported> native_command(
    const ExecutionProfile& request,
    diag::DiagBag& bag) {
  const std::string_view dir = request.out_dir.as_view();
  if (!create_bundle_dir(dir)) {
    const u32 index = bag.emit<i18n::Key::PipelineProfileDirectoryFailed>(
        DiagCode::ProfileDirectoryFailed, diag::Span{}, dir);
    (void)index;
    return base::make_err(diag::Reported{});
  }
  std::vector<std::string> argv;
  std::string raw;
#if BUILD_FLAG(IS_OS_MAC)
  raw = std::string(dir) + "/profile.trace";
  argv = {"xcrun",    "xctrace", "record",   "--template", "Time Profiler",
          "--output", raw,       "--launch", "--",         request.exe_path};
#elif BUILD_FLAG(IS_OS_LINUX)
  raw = std::string(dir) + "/perf.data";
  argv = {"perf", "record",        "-F", "99", "-g", "-o", raw,
          "--",   request.exe_path};
#else
  bag.emit<i18n::Key::PipelineProfilerUnavailable>(
      DiagCode::ProfilerUnavailable, diag::Span{});
  return base::make_err(diag::Reported{});
#endif
  for (const std::string_view arg : request.args) {
    argv.emplace_back(arg);
  }
  return base::make_ok(
      ProfileCommand{.argv = std::move(argv), .raw_path = std::move(raw)});
}

base::Result<ProfileCommand, diag::Reported> wasm_command(
    const ExecutionProfile& request,
    diag::DiagBag& bag) {
  const std::string_view dir = request.out_dir.as_view();
  if (!create_bundle_dir(dir)) {
    const u32 index = bag.emit<i18n::Key::PipelineProfileDirectoryFailed>(
        DiagCode::ProfileDirectoryFailed, diag::Span{}, dir);
    (void)index;
    return base::make_err(diag::Reported{});
  }
  const std::optional<std::string> interpreter = find_interpreter();
  if (!interpreter.has_value()) {
    bag.emit<i18n::Key::PipelineWasmInterpreterUnavailable>(
        DiagCode::WasmInterpreterUnavailable, diag::Span{});
    return base::make_err(diag::Reported{});
  }
  const std::string shim = std::string(dir) + "/wasm_run.mjs";
  const std::span<const u8> bytes(K_ALCY_WASM_SHIM,
                                  static_cast<usize>(K_ALCY_WASM_SHIM_LEN));
  if (!io::write_file(bytes, shim)) {
    const u32 index = bag.emit<i18n::Key::PipelineProfileDirectoryFailed>(
        DiagCode::ProfileDirectoryFailed, diag::Span{}, shim);
    (void)index;
    return base::make_err(diag::Reported{});
  }
  std::vector<std::string> argv = {*interpreter, "--cpu-prof",
                                   "--cpu-prof-dir=" + std::string(dir), shim,
                                   request.exe_path};
  for (const std::string_view arg : request.args) {
    argv.emplace_back(arg);
  }
  return base::make_ok(
      ProfileCommand{.argv = std::move(argv), .raw_path = std::string(dir)});
}

}  // namespace pipeline
