// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "path/path.h"

namespace pipeline {

enum class SpawnError : u8 {
  EmptyArgv,
  SpawnFailed,
  WaitFailed,
};

// How a child process ended. A process a signal killed has no exit
// status of its own, and reporting both through one number spends a
// range on a distinction the caller cannot see, so they are two fields.
struct SpawnOutcome {
  // The status the process exited with, or the signal that ended it.
  i32 code = 0;
  // Whether `code` names a signal rather than an exit status. A host
  // without signals reports the status its process died with instead, so
  // this is false for it however the process ended.
  bool signaled = false;
};

// What a child process wrote to standard output, when a caller asked
// this process to drain and count it rather than inherit it.
struct CapturedSpawn {
  SpawnOutcome outcome;
  // The bytes the child wrote to standard output. A converter reads them
  // in place; a caller that only counts them ignores the string.
  std::string output;
  u64 output_bytes = 0;
};

// The executable `name` resolves to on PATH: the first entry holding a
// file this host can run, spelled as the path that was found. An empty
// entry is skipped rather than read as the process's own directory, and
// an entry whose spelling `path::Path` cannot represent is not searched.
// On Windows a bare name is also probed with the `.exe` and `.com`
// suffixes, the ones a process start here can run. Nothing when no entry
// holds such a file.
[[nodiscard]] std::optional<path::Path> resolve_executable(
    std::string_view name);

// Runs argv synchronously without a shell. Arguments must not contain NUL
// bytes.
base::Result<SpawnOutcome, SpawnError> run_command(
    const std::vector<std::string>& argv);

// Runs argv like run_command, except that the child's standard output is a
// pipe this process drains and counts instead of the terminal, so the bytes
// never land in a stream this process renders its own output on. Standard
// input and standard error are inherited either way. The bytes are not kept:
// the count is the whole of what the caller does with them.
base::Result<CapturedSpawn, SpawnError> run_command_capture(
    const std::vector<std::string>& argv);

}  // namespace pipeline
