// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pipeline/wasm_launch.h"

#include <algorithm>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "config/build_config.h"
#include "fpag/base/numeric.h"
#include "fpag/io/io_util.h"
#include "path/path.h"

#if BUILD_FLAG(IS_OS_WIN)
#include <direct.h>
#else
#include <unistd.h>
#endif

namespace pipeline {

namespace {

bool is_executable(const path::Path& file) {
#if BUILD_FLAG(IS_OS_WIN)
  if (!io::is_file(std::string(file.as_view()))) {
    return false;
  }
  const std::string_view spelling = file.as_view();
  const usize dot = spelling.rfind('.');
  if (dot == std::string_view::npos) {
    return false;
  }
  std::string suffix(spelling.substr(dot));
  std::transform(suffix.begin(), suffix.end(), suffix.begin(), ::tolower);
  return suffix == ".exe" || suffix == ".com" || suffix == ".bat" ||
         suffix == ".cmd";
#else
  return ::access(file.c_str(), X_OK) == 0;
#endif
}

// The next entry of PATH, and the rest after it. An empty entry names
// the process's own directory, which the search deliberately skips.
bool next_entry(std::string_view& remaining, std::string_view& entry) {
  const char separator =
#if BUILD_FLAG(IS_OS_WIN)
      ';';
#else
      ':';
#endif
  while (!remaining.empty()) {
    const usize end = remaining.find(separator);
    entry = remaining.substr(0, end);
    if (end == std::string_view::npos) {
      remaining = std::string_view();
    } else {
      remaining.remove_prefix(end + 1);
    }
    if (!entry.empty()) {
      return true;
    }
  }
  return false;
}

}  // namespace

bool on_path(std::string_view executable) {
  const char* const path_env = std::getenv("PATH");
  if (path_env == nullptr) {
    return false;
  }
  std::vector<std::string> names;
  names.emplace_back(executable);
#if BUILD_FLAG(IS_OS_WIN)
  // A Windows pair resolves an extensionless name through its executable
  // extensions; probing for exactly the file that exists is the same act.
  names.emplace_back(std::string(executable) + ".com");
  names.emplace_back(std::string(executable) + ".exe");
  names.emplace_back(std::string(executable) + ".bat");
  names.emplace_back(std::string(executable) + ".cmd");
#endif
  std::string_view remaining(path_env);
  std::string_view entry;
  while (next_entry(remaining, entry)) {
    // An entry is the platform's own spelling: folded to the canonical
    // form the join appends to. An entry the spelling cannot represent
    // is not searched.
    base::Result<path::Path, path::PathError> dir =
        path::Path::from_native(entry);
    if (dir.is_err()) {
      continue;
    }
    const path::Path joined = std::move(dir).unwrap();
    for (const std::string& name : names) {
      if (is_executable(joined.join(name))) {
        return true;
      }
    }
  }
  return false;
}

}  // namespace pipeline
