// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pipeline/wasm_launch.h"

#include <algorithm>
#include <cstdlib>
#include <string>
#include <string_view>

#include "config/build_config.h"
#include "fpag/base/numeric.h"
#include "fpag/io/io_util.h"

#if BUILD_FLAG(IS_OS_WIN)
#include <direct.h>
#else
#include <unistd.h>
#endif

namespace pipeline {

namespace {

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

}  // namespace pipeline
