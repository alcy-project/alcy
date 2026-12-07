// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pipeline/wasm_launch.h"

#include <algorithm>
#include <cstdlib>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "config/build_config.h"
#include "diag/bag.h"
#include "diag/span.h"
#include "fpag/base/numeric.h"
#include "fpag/io/io_util.h"
#include "i18n/messages.h"
#include "pipeline/diag_code.h"

#if BUILD_FLAG(IS_OS_WIN)
#include <direct.h>
#else
#include <unistd.h>
#endif

namespace pipeline {

// The generated translation unit owns the shim's bytes.
extern const u8 K_ALCY_WASM_SHIM[];
extern const u64 K_ALCY_WASM_SHIM_LEN;

namespace {

constexpr std::string_view WASM_SHIM_NAME = "wasm_run.mjs";

bool is_executable(const std::string& file) {
#if BUILD_FLAG(IS_OS_WIN)
  if (!io::is_file(file)) {
    return false;
  }
  const usize dot = file.rfind('.');
  if (dot == std::string::npos) {
    return false;
  }
  std::string suffix = file.substr(dot);
  std::transform(suffix.begin(), suffix.end(), suffix.begin(), ::tolower);
  return suffix == ".exe" || suffix == ".com" || suffix == ".bat" ||
         suffix == ".cmd";
#else
  return ::access(file.c_str(), X_OK) == 0;
#endif
}

}  // namespace

bool on_path(std::string_view executable) {
  const char* const path_env = std::getenv("PATH");
  if (path_env == nullptr) {
    return false;
  }
  const char separator =
#if BUILD_FLAG(IS_OS_WIN)
      ';';
#else
      ':';
#endif
  std::string_view remaining(path_env);
  while (!remaining.empty()) {
    const usize end = remaining.find(separator);
    const std::string_view entry = remaining.substr(0, end);
    if (!entry.empty() &&
        is_executable(std::string(entry) + "/" + std::string(executable))) {
      return true;
    }
    if (end == std::string_view::npos) {
      break;
    }
    remaining.remove_prefix(end + 1);
  }
  return false;
}

base::Result<WasmLaunch, diag::Reported> prepare_wasm_launch(
    std::string_view dir,
    diag::DiagBag& bag) {
  std::string interpreter;
  for (const std::string_view candidate : {"node", "bun"}) {
    if (on_path(candidate)) {
      interpreter = candidate;
      break;
    }
  }
  if (interpreter.empty()) {
    bag.emit<i18n::Key::PipelineWasmInterpreterUnavailable>(
        DiagCode::WasmInterpreterUnavailable, diag::Span{});
    return base::make_err(diag::Reported{});
  }
  const std::string shim = std::string(dir) + "/" + std::string(WASM_SHIM_NAME);
  const std::span<const u8> bytes(K_ALCY_WASM_SHIM,
                                  static_cast<usize>(K_ALCY_WASM_SHIM_LEN));
  if (!io::write_file(bytes, shim)) {
    bag.emit<i18n::Key::PipelineProfileShimWriteFailed>(
        DiagCode::ProfileShimWriteFailed, diag::Span{}, shim);
    return base::make_err(diag::Reported{});
  }
  return base::make_ok(
      WasmLaunch{.interpreter = std::move(interpreter), .shim_path = shim});
}

}  // namespace pipeline
