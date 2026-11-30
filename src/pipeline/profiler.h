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

// What a run measures. The tool that captures it is chosen by the target
// and host, not by the caller: CPU uses the host profiler on a native
// target and the JavaScript engine's profiler on a wasm target, while
// memory is always a runtime allocator hook.
enum class ProfilerKind : u8 {
  Cpu,
  Memory,
};

constexpr u8 CPU_PROFILER_BIT = 1;
constexpr u8 MEMORY_PROFILER_BIT = 2;

constexpr u8 profiler_bit(ProfilerKind kind) {
  return kind == ProfilerKind::Cpu ? CPU_PROFILER_BIT : MEMORY_PROFILER_BIT;
}

constexpr bool profiler_enabled(u8 mask, ProfilerKind kind) {
  return (mask & profiler_bit(kind)) != 0;
}

// Fallback bundle location and labels when the caller names none.
constexpr std::string_view BUNDLE_CURRENT_DIR = ".";
constexpr std::string_view BUNDLE_PATH_SEPARATOR = "/";
constexpr std::string_view BUNDLE_DRIVER_LABEL = "driver";
constexpr std::string_view BUNDLE_FALLBACK_LABEL = "test";

// File names inside a capture bundle.
constexpr std::string_view PERF_DATA_NAME = "perf.data";
constexpr std::string_view XCTRACE_TRACE_NAME = "profile.trace";
constexpr std::string_view CPUPROFILE_NAME = "profile.cpuprofile";
constexpr std::string_view WASM_SHIM_NAME = "wasm_run.mjs";
constexpr std::string_view CPU_FOLDED_NAME = "cpu.folded";
constexpr std::string_view CPU_PB_NAME = "cpu.pb";
constexpr std::string_view CPU_SVG_NAME = "cpu.svg";
constexpr std::string_view MEMORY_RAW_NAME = "memory.raw";
constexpr std::string_view MEMORY_FOLDED_NAME = "memory.folded";
constexpr std::string_view MEMORY_PB_NAME = "memory.pb";
constexpr std::string_view MEMORY_SVG_NAME = "memory.svg";

u8 profiler_mask(std::span<const ProfilerKind> kinds);

// The stamp in a profile bundle's directory name, shared by run and test.
std::string profile_timestamp();

std::optional<ProfilerKind> profiler_from_name(std::string_view name);

// The capture a run asked for: where the bundle goes and what program
// the wrapper has to start. The program's own arguments stay in order
// behind the executable.
struct ExecutionProfile {
  path::Path out_dir;
  std::string target_name;
  std::string exe_path;
  bool target_is_wasm = false;
  std::span<const std::string_view> args;
  // When memory capture runs beside a CPU wrapper, the target itself
  // has to open the raw record: redirecting descriptor 3 in the profiler
  // process changes what the profiler's own child can see.
  std::string memory_raw_path;
};

// A command that captures the profile instead of starting the program
// directly, plus the raw file it is expected to write.
struct ProfileCommand {
  std::vector<std::string> argv;
  std::string raw_path;
};

// Creates the bundle directory for a capture that has no wrapper.
base::Result<void, diag::Reported> prepare_bundle(const path::Path& out_dir,
                                                  diag::DiagBag& bag);

// Creates the bundle directory and builds the CPU capture's argv. The
// executable's own exit status is what the profiler returns.
base::Result<ProfileCommand, diag::Reported> cpu_command(
    const ExecutionProfile& request,
    diag::DiagBag& bag);

// Writes the captured CPU profile into the bundle's cpu.* reports.
base::Result<void, diag::Reported> write_cpu_bundle(
    const ExecutionProfile& request,
    const ProfileCommand& command,
    diag::DiagBag& bag);

// What a run captured and where the host writes its reports. The
// profile and capture are empty when that capture was not requested.
struct ProfileBundleRequest {
  std::optional<ExecutionProfile> profile;
  std::optional<ProfileCommand> capture;
  path::Path out_dir;
  std::string target_name;
  bool memory = false;
  u32 sample_rate = 1;
};

// Writes the reports the requested captures left in the bundle: CPU
// first, then memory.
base::Result<void, diag::Reported> write_profile_bundles(
    const ProfileBundleRequest& request,
    diag::DiagBag& bag);

// Reads the runtime's raw allocation totals and writes the bundle's
// memory.* reports.
base::Result<void, diag::Reported> write_memory_bundle(
    const path::Path& out_dir,
    std::string_view target_name,
    u32 sample_rate,
    diag::DiagBag& bag);

}  // namespace pipeline
