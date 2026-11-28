// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "diag/bag.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "path/path.h"

namespace pipeline {

// What captures an execution profile. `native` uses the host's profiler
// (perf on Linux, xctrace on macOS); `wasm` uses the JavaScript engine's
// CPU profiler. `off` is the default and adds no wrapper to a run.
enum class ProfilerKind : u8 {
  Off,
  Native,
  Wasm,
};

std::optional<ProfilerKind> profiler_from_name(std::string_view name);
std::string_view profiler_name(ProfilerKind kind);

// The capture a run asked for: where the bundle goes and what program
// the wrapper has to start. The program's own arguments stay in order
// behind the executable.
struct ExecutionProfile {
  ProfilerKind kind = ProfilerKind::Off;
  path::Path out_dir;
  std::string target_name;
  std::string exe_path;
  std::span<const std::string_view> args;
};

// A command that captures the profile instead of starting the program
// directly, plus the raw file it is expected to write.
struct ProfileCommand {
  std::vector<std::string> argv;
  std::string raw_path;
};

// Creates the bundle directory and builds the native profiler's argv.
// The executable's own exit status is what the profiler returns.
base::Result<ProfileCommand, diag::Reported> native_command(
    const ExecutionProfile& request,
    diag::DiagBag& bag);

// Writes the embedded WASI shim into the bundle and builds the
// JavaScript engine's argv. The cpuprofile name is engine-chosen, so
// `raw_path` names the directory the capture lands in.
base::Result<ProfileCommand, diag::Reported> wasm_command(
    const ExecutionProfile& request,
    diag::DiagBag& bag);

// Converts the raw capture into folded stacks and writes the bundle's
// folded.txt, profile.pb, and flamegraph.svg beside it.
base::Result<void, diag::Reported> write_bundle(const ExecutionProfile& request,
                                                const ProfileCommand& command,
                                                diag::DiagBag& bag);

}  // namespace pipeline
