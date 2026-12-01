// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pipeline/profiler.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "codegen/backend.h"
#include "config/build_config.h"
#if !BUILD_FLAG(IS_OS_WIN)
#include <unistd.h>
#endif
#include "diag/bag.h"
#include "diag/span.h"
#include "fpag/io/io_util.h"
#include "fpag/io/temp_dir.h"
#include "i18n/messages.h"
#include "pipeline/diag_code.h"
#include "pipeline/spawn.h"
#include "profile/folded.h"
#include "profile/report.h"

namespace pipeline {

std::string profile_timestamp() {
  const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::system_clock::now().time_since_epoch());
  return std::to_string(now.count());
}

u8 profiler_mask(std::span<const ProfilerKind> kinds) {
  u8 mask = 0;
  for (const ProfilerKind kind : kinds) {
    mask |= profiler_bit(kind);
  }
  return mask;
}

std::optional<ProfilerKind> profiler_from_name(std::string_view name) {
  if (name == "cpu") {
    return ProfilerKind::Cpu;
  }
  if (name == "memory") {
    return ProfilerKind::Memory;
  }
  return std::nullopt;
}

// The generated translation unit owns the shim's bytes.
extern const u8 K_ALCY_WASM_SHIM[];
extern const u64 K_ALCY_WASM_SHIM_LEN;

namespace {

constexpr std::string_view PATH_ENTRY_SEPARATOR = "/";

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

bool on_path(std::string_view executable) {
  const char* const path_env = std::getenv("PATH");
  if (path_env == nullptr) {
    return false;
  }
  const char separator = BUILD_FLAG(IS_OS_WIN) ? ';' : ':';
  std::string_view remaining(path_env);
  while (!remaining.empty()) {
    const usize end = remaining.find(separator);
    const std::string_view entry = remaining.substr(0, end);
    if (!entry.empty() &&
        is_executable(std::string(entry) + std::string(PATH_ENTRY_SEPARATOR) +
                      std::string(executable))) {
      return true;
    }
    if (end == std::string_view::npos) {
      break;
    }
    remaining.remove_prefix(end + 1);
  }
  return false;
}

std::optional<std::string> find_interpreter() {
  for (const std::string_view candidate : {"node", "bun"}) {
    if (on_path(candidate)) {
      return std::string(candidate);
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

bool write_shim(const ExecutionProfile& request, diag::DiagBag& bag) {
  const std::string shim = std::string(request.out_dir.as_view()) +
                           std::string(BUNDLE_PATH_SEPARATOR) +
                           std::string(WASM_SHIM_NAME);
  const std::span<const u8> bytes(K_ALCY_WASM_SHIM,
                                  static_cast<usize>(K_ALCY_WASM_SHIM_LEN));
  if (io::write_file(bytes, shim)) {
    return true;
  }
  bag.emit<i18n::Key::PipelineProfileShimWriteFailed>(
      DiagCode::ProfileShimWriteFailed, diag::Span{}, shim);
  return false;
}

bool write_bytes(const std::string& path, std::span<const u8> bytes) {
  return io::write_file(bytes, path);
}

bool write_text(const std::string& path, std::string_view text) {
  const std::span<const u8> bytes(reinterpret_cast<const u8*>(text.data()),
                                  text.size());
  return write_bytes(path, bytes);
}

bool write_bundle_reports(std::string_view dir,
                          std::string_view folded_name,
                          std::string_view pb_name,
                          std::string_view svg_name,
                          std::string_view folded,
                          std::span<const u8> pprof,
                          std::string_view svg) {
  const std::string base(dir);
  return write_text(base + std::string(BUNDLE_PATH_SEPARATOR) +
                        std::string(folded_name),
                    folded) &&
         write_bytes(
             base + std::string(BUNDLE_PATH_SEPARATOR) + std::string(pb_name),
             pprof) &&
         write_text(
             base + std::string(BUNDLE_PATH_SEPARATOR) + std::string(svg_name),
             svg);
}

void discard_capture(std::string_view dir,
                     std::initializer_list<std::string_view> names) {
  for (const std::string_view name : names) {
    io::remove_file(std::string(dir) + std::string(BUNDLE_PATH_SEPARATOR) +
                    std::string(name));
  }
}

void discard_cpu_capture(std::string_view dir) {
  discard_capture(
      dir, {PERF_DATA_NAME, XCTRACE_TRACE_NAME, CPUPROFILE_NAME, WASM_SHIM_NAME,
            CPU_FOLDED_NAME, CPU_PB_NAME, CPU_SVG_NAME});
}

void discard_memory_capture(std::string_view dir) {
  discard_capture(dir, {MEMORY_RAW_NAME, MEMORY_FOLDED_NAME, MEMORY_PB_NAME,
                        MEMORY_SVG_NAME});
}

}  // namespace

base::Result<void, diag::Reported> prepare_bundle(const path::Path& out_dir,
                                                  diag::DiagBag& bag) {
  if (create_bundle_dir(out_dir.as_view())) {
    return base::make_ok();
  }
  bag.emit<i18n::Key::PipelineProfileDirectoryFailed>(
      DiagCode::ProfileDirectoryFailed, diag::Span{}, out_dir.as_view());
  return base::make_err(diag::Reported{});
}

// Puts the program at the end of a capture command. When memory capture
// runs too, a shell opens the raw record as the program's descriptor 3:
// redirecting it in the profiler process would give the profiler itself
// that descriptor instead of its own files.
void append_target(std::vector<std::string>& argv,
                   const ExecutionProfile& request) {
  if (!request.memory_raw_path.empty()) {
    argv.push_back("/bin/sh");
    argv.push_back("-c");
    argv.push_back("exec 3>\"$1\"; shift; exec \"$@\"");
    argv.push_back("sh");
    argv.push_back(request.memory_raw_path);
  }
  argv.push_back(request.exe_path);
  for (const std::string_view arg : request.args) {
    argv.emplace_back(arg);
  }
}

base::Result<ProfileCommand, diag::Reported> cpu_command(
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
  if (request.target_is_wasm) {
    const std::optional<std::string> interpreter = find_interpreter();
    if (!interpreter.has_value()) {
      bag.emit<i18n::Key::PipelineWasmInterpreterUnavailable>(
          DiagCode::WasmInterpreterUnavailable, diag::Span{});
      return base::make_err(diag::Reported{});
    }
    if (!write_shim(request, bag)) {
      return base::make_err(diag::Reported{});
    }
    const std::string shim = std::string(dir) +
                             std::string(BUNDLE_PATH_SEPARATOR) +
                             std::string(WASM_SHIM_NAME);
    argv = {*interpreter, "--cpu-prof", "--cpu-prof-dir=" + std::string(dir),
            "--cpu-prof-name=" + std::string(CPUPROFILE_NAME), shim};
    raw = std::string(dir) + std::string(BUNDLE_PATH_SEPARATOR) +
          std::string(CPUPROFILE_NAME);
  } else {
#if BUILD_FLAG(IS_OS_MAC)
    if (!on_path("xcrun")) {
      bag.emit<i18n::Key::PipelineProfilerUnavailable>(
          DiagCode::ProfilerUnavailable, diag::Span{});
      return base::make_err(diag::Reported{});
    }
    raw = std::string(dir) + std::string(BUNDLE_PATH_SEPARATOR) +
          std::string(XCTRACE_TRACE_NAME);
    argv = {"xcrun",         "xctrace",  "record",   "--template",
            "Time Profiler", "--output", raw,        "--no-prompt",
            "--time-limit",  "120s",     "--launch", "--"};
#elif BUILD_FLAG(IS_OS_LINUX)
    if (!on_path("perf")) {
      bag.emit<i18n::Key::PipelineProfilerUnavailable>(
          DiagCode::ProfilerUnavailable, diag::Span{});
      return base::make_err(diag::Reported{});
    }
    raw = std::string(dir) + std::string(BUNDLE_PATH_SEPARATOR) +
          std::string(PERF_DATA_NAME);
    argv = {"perf", "record", "-F", "99", "-g", "-o", raw, "--"};
#else
    bag.emit<i18n::Key::PipelineProfilerUnavailable>(
        DiagCode::ProfilerUnavailable, diag::Span{});
    return base::make_err(diag::Reported{});
#endif
  }
  append_target(argv, request);
  return base::make_ok(
      ProfileCommand{.argv = std::move(argv), .raw_path = std::move(raw)});
}

base::Result<void, diag::Reported> write_cpu_bundle(
    const ExecutionProfile& request,
    const ProfileCommand& command,
    diag::DiagBag& bag) {
  const std::string_view dir = request.out_dir.as_view();
  std::optional<profile::FoldedResult> parsed;
  if (request.target_is_wasm) {
    parsed = profile::from_cpuprofile(io::read_file(command.raw_path));
  } else {
#if BUILD_FLAG(IS_OS_MAC)
    const io::TempDir scratch = io::TempDir::create_unique("alcy_profile_");
    const std::string xml = scratch.join("trace.xml");
    auto exported = run_command_capture(
        {"xcrun", "xctrace", "export", "--input", command.raw_path, "--xpath",
         "/trace-toc/run[@number=\"1\"]/data/table[@schema=\"time-profile\"]",
         "--output", xml});
    if (exported.is_err()) {
      discard_cpu_capture(request.out_dir.as_view());
      bag.emit<i18n::Key::PipelineProfileConversionFailed>(
          DiagCode::ProfileConversionFailed, diag::Span{});
      return base::make_err(diag::Reported{});
    }
    parsed = profile::from_xctrace_xml(io::read_file(xml));
#else
    auto script =
        run_command_capture({"perf", "script", "-i", command.raw_path});
    if (script.is_err()) {
      discard_cpu_capture(request.out_dir.as_view());
      bag.emit<i18n::Key::PipelineProfileConversionFailed>(
          DiagCode::ProfileConversionFailed, diag::Span{});
      return base::make_err(diag::Reported{});
    }
    parsed = profile::from_perf_script(std::move(script).unwrap().output);
#endif
  }
  if (!parsed.has_value() || parsed->is_err()) {
    discard_cpu_capture(request.out_dir.as_view());
    bag.emit<i18n::Key::PipelineProfileConversionFailed>(
        DiagCode::ProfileConversionFailed, diag::Span{});
    return base::make_err(diag::Reported{});
  }
  const profile::FoldedStacks stacks = std::move(*parsed).unwrap();
  if (stacks.empty()) {
    discard_cpu_capture(request.out_dir.as_view());
    bag.emit<i18n::Key::PipelineProfileConversionFailed>(
        DiagCode::ProfileConversionFailed, diag::Span{});
    return base::make_err(diag::Reported{});
  }
  const std::vector<u8> pprof = profile::write_pprof(stacks);
  const bool ok = write_bundle_reports(
      dir, CPU_FOLDED_NAME, CPU_PB_NAME, CPU_SVG_NAME, profile::to_text(stacks),
      pprof, profile::write_flamegraph(stacks, request.target_name));
  if (!ok) {
    discard_cpu_capture(request.out_dir.as_view());
    bag.emit<i18n::Key::PipelineProfileBundleWriteFailed>(
        DiagCode::ProfileBundleWriteFailed, diag::Span{});
    return base::make_err(diag::Reported{});
  }
  return base::make_ok();
}

base::Result<void, diag::Reported> write_profile_bundles(
    const ProfileBundleRequest& request,
    diag::DiagBag& bag) {
  bool failed = false;
  if (request.profile.has_value() && request.capture.has_value()) {
    failed = write_cpu_bundle(*request.profile, *request.capture, bag).is_err();
  }
  if (request.memory) {
    const base::Result<void, diag::Reported> converted = write_memory_bundle(
        request.out_dir, request.target_name, request.sample_rate, bag);
    failed = converted.is_err() || failed;
  }
  if (failed) {
    return base::make_err(diag::Reported{});
  }
  return base::make_ok();
}

base::Result<void, diag::Reported> write_memory_bundle(
    const path::Path& out_dir,
    std::string_view target_name,
    u32 sample_rate,
    diag::DiagBag& bag) {
  const std::string raw_path = std::string(out_dir.as_view()) +
                               std::string(BUNDLE_PATH_SEPARATOR) +
                               std::string(MEMORY_RAW_NAME);
  const std::string raw = io::read_file(raw_path);
  if (raw.size() < codegen::PROFILE_RECORD_BYTES) {
    discard_memory_capture(out_dir.as_view());
    bag.emit<i18n::Key::PipelineProfileConversionFailed>(
        DiagCode::ProfileConversionFailed, diag::Span{});
    return base::make_err(diag::Reported{});
  }
  const auto read_u64 = [&](usize offset) {
    u64 value = 0;
    for (usize i = 0; i < codegen::PROFILE_FIELD_BYTES; ++i) {
      value |= static_cast<u64>(static_cast<u8>(raw[offset + i])) << (i * 8);
    }
    return value;
  };
  profile::AllocationProfile profile{
      {"allocation", read_u64(codegen::PROFILE_BYTES_FIELD) * sample_rate,
       read_u64(codegen::PROFILE_OBJECTS_FIELD) * sample_rate}};
  const std::vector<u8> pprof = profile::write_pprof(profile);
  const std::string_view dir = out_dir.as_view();
  const bool ok =
      write_bundle_reports(dir, MEMORY_FOLDED_NAME, MEMORY_PB_NAME,
                           MEMORY_SVG_NAME, profile::to_text(profile), pprof,
                           profile::write_flamegraph(profile, target_name));
  if (!ok) {
    discard_memory_capture(dir);
    bag.emit<i18n::Key::PipelineProfileBundleWriteFailed>(
        DiagCode::ProfileBundleWriteFailed, diag::Span{});
    return base::make_err(diag::Reported{});
  }
  return base::make_ok();
}

}  // namespace pipeline
