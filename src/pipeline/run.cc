// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pipeline/run.h"

#include <chrono>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diag/bag.h"
#include "diag/span.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/io/temp_dir.h"
#include "i18n/messages.h"
#include "lowering/lowering.h"
#include "path/path.h"
#include "pipeline/artifact.h"
#include "pipeline/build.h"
#include "pipeline/build_plan.h"
#include "pipeline/cache.h"
#include "pipeline/diag_code.h"
#include "pipeline/emit_mode.h"
#include "pipeline/pipeline_context.h"
#include "pipeline/profiler.h"
#include "pipeline/spawn.h"
#include "pipeline/wasm_launch.h"
#include "source/source.h"

namespace pipeline {

namespace {

// Executes a linked program with inherited stdio, forwarding args to it.
base::Result<RunOutcome, diag::Reported> execute(
    PipelineContext& ctx,
    const BuildPlan& plan,
    const std::string& exe_path,
    std::string_view target,
    std::span<const std::string_view> args,
    AnnounceExec announce,
    const void* announce_ctx,
    AnnounceBuilt announce_built,
    u64 build_ns) {
  std::vector<std::string> argv;
  argv.reserve(args.size() + 3);
  // A wasm target's WASI shim lives until the spawned process has exited.
  std::optional<io::TempDir> wasm_temp;
  std::optional<ExecutionProfile> active_profile;
  std::optional<ProfileCommand> capture;
  const bool memory = profiler_enabled(plan.profilers, ProfilerKind::Memory);
  std::string raw_path;
  if (plan.profilers == 0) {
    if (ctx.target.is_wasm()) {
      // wasm has no exec image; the WASI host the JavaScript engines
      // provide is what can run it. The directory lives until execute
      // returns, past the wait on the child.
      wasm_temp.emplace(io::TempDir::create_unique("alcy_wasm_"));
      base::Result<WasmLaunch, diag::Reported> launch =
          prepare_wasm_launch(wasm_temp->path(), ctx.bag);
      if (launch.is_err()) {
        return base::make_err(std::move(launch).unwrap_err());
      }
      WasmLaunch wasm = std::move(launch).unwrap();
      argv.emplace_back(std::move(wasm.interpreter));
      argv.emplace_back(std::move(wasm.shim_path));
    }
    argv.emplace_back(exe_path);
  } else {
    if (!plan.profile_out.has_value()) {
      const u32 index = ctx.bag.emit<i18n::Key::PipelineProfileDirectoryFailed>(
          DiagCode::ProfileDirectoryFailed, diag::Span{}, ".");
      (void)index;
      return base::make_err(diag::Reported{});
    }
    if (memory) {
      raw_path = std::string(plan.profile_out->as_view()) +
                 std::string(BUNDLE_PATH_SEPARATOR) +
                 std::string(MEMORY_RAW_NAME);
    }
    if (memory && !profiler_enabled(plan.profilers, ProfilerKind::Cpu)) {
      base::Result<void, diag::Reported> prepared =
          prepare_bundle(*plan.profile_out, ctx.bag);
      if (prepared.is_err()) {
        return base::make_err(std::move(prepared).unwrap_err());
      }
    }
    if (profiler_enabled(plan.profilers, ProfilerKind::Cpu)) {
      const ExecutionProfile profile{.out_dir = *plan.profile_out,
                                     .target_name = std::string(target),
                                     .exe_path = exe_path,
                                     .target_is_wasm = ctx.target.is_wasm(),
                                     .args = args,
                                     .memory_raw_path = raw_path};
      base::Result<ProfileCommand, diag::Reported> command =
          cpu_command(profile, ctx.bag);
      if (command.is_err()) {
        return base::make_err(std::move(command).unwrap_err());
      }
      capture = std::move(command).unwrap();
      active_profile = profile;
      argv = capture->argv;
    } else {
      argv.emplace_back(exe_path);
    }
  }
  // The CPU wrapper already carries the program's arguments; an
  // unwrapped start needs them appended here.
  if (!capture.has_value()) {
    for (std::string_view arg : args) {
      argv.emplace_back(arg);
    }
  }
  // Announced here rather than at the entry point because everything
  // above it is the compiler's own work: until the program starts, the
  // reader is waiting on a build, and saying otherwise would be a
  // claim about work that has not been done.
  if (announce_built != nullptr) {
    announce_built(target, build_ns, announce_ctx);
  }
  if (announce != nullptr) {
    announce(target, announce_ctx);
  }
  // A CPU wrapper opens the memory record from a shell around the
  // target, so this process must not redirect descriptor 3 in the
  // profiler itself.
  const bool shell_opens_record = memory && capture.has_value();
  base::Result<SpawnOutcome, SpawnError> executed =
      memory && !shell_opens_record ? run_command_profiled(argv, raw_path)
                                    : run_command(argv);
  if (executed.is_err()) {
    const u32 index = ctx.bag.emit<i18n::Key::PipelineCannotExecute>(
        DiagCode::LinkError, exe_path);
    (void)index;
    return base::make_err(diag::Reported{});
  }
  const ProfileBundleRequest request{
      .profile = active_profile,
      .capture = capture,
      .out_dir = plan.profile_out.value_or(
          path::Path::from_native(BUNDLE_CURRENT_DIR).unwrap()),
      .target_name = std::string(target),
      .memory = memory,
      .sample_rate = plan.profile.memory_sample_rate};
  base::Result<void, diag::Reported> reports =
      write_profile_bundles(request, ctx.bag);
  if (reports.is_err()) {
    return base::make_err(std::move(reports).unwrap_err());
  }
  const SpawnOutcome ending = std::move(executed).unwrap();
  // A program a signal ended has no exit status to hand on, and a run
  // says so the way a shell does: 128 above the signal.
  const i32 exit_code = ending.signaled ? 128 + ending.code : ending.code;
  return base::make_ok(RunOutcome{.exit_code = exit_code});
}

}  // namespace

base::Result<RunOutcome, diag::Reported> run_package(
    PipelineContext& ctx,
    const path::Path& root,
    source::FileId manifest_file,
    std::string_view manifest_name,
    const BuildPlan& plan,
    std::span<const std::string_view> args,
    AnnounceExec announce,
    const void* announce_ctx,
    const BuildProgressObserver* progress,
    AnnounceBuilt announce_built) {
  const auto started = std::chrono::steady_clock::now();
  if (ctx.target.is_wasm() && !on_path("node") && !on_path("bun")) {
    // Nothing downstream of the build can start the module, so say so
    // before paying for one.
    const u32 index =
        ctx.bag.emit<i18n::Key::PipelineWasmInterpreterUnavailable>(
            DiagCode::WasmInterpreterUnavailable, diag::Span{});
    (void)index;
    return base::make_err(diag::Reported{});
  }
  std::string package_name;
  base::Result<std::vector<Artifact>, diag::Reported> targets =
      resolve_artifacts(ctx, root, manifest_file, manifest_name,
                        ArtifactScope::BinOnly, &package_name);
  if (targets.is_err() || ctx.bag.has_errors()) {
    return base::make_err(diag::Reported{});
  }
  std::vector<Artifact> resolved = std::move(targets).unwrap();
  if (progress != nullptr && progress->begin != nullptr) {
    progress->begin(progress->ctx, package_name, resolved.size(), false);
  }
  if (resolved.empty()) {
    // A library builds but never runs: there is no entry to execute.
    const u32 index = ctx.bag.emit<i18n::Key::PipelineManifestNoBinToRun>(
        DiagCode::NoTargets, manifest_name);
    (void)index;
    return base::make_err(diag::Reported{});
  }
  Artifact& bin = resolved.front();
  if (!check_entry_point(ctx, bin)) {
    return base::make_err(diag::Reported{});
  }
  // The executable lands in a scratch directory the run owns: a run
  // leaves no artifact of its own behind - the cache entry the lowering
  // stores is the build's shape, keyed the same way - and the front half
  // of the lifecycle is the
  // one a build runs - cache included, so a run after a build rebuilds
  // nothing.
  io::TempDir scratch = io::TempDir::create_unique("alcy_run_");
  const std::string suffix =
      ctx.target.is_wasm() ? std::string(".wasm") : std::string(exe_suffix());
  const std::string exe_path = scratch.join(std::string("main") + suffix);
  const PlannedArtifact planned{&bin, EmitMode::Executable, exe_path};
  std::optional<FrontCache> front_cache;
  base::Result<lowering::LoweredPackage, diag::Reported> lowered =
      lower_target(ctx, planned, root, manifest_file, nullptr, &front_cache);
  if (lowered.is_err() || ctx.bag.has_errors()) {
    return base::make_err(diag::Reported{});
  }
  lowering::LoweredPackage package = std::move(lowered).unwrap();
  if (emit_target(ctx, planned, plan, package, front_cache).is_err() ||
      ctx.bag.has_errors()) {
    return base::make_err(diag::Reported{});
  }
  const u64 build_ns =
      static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                           std::chrono::steady_clock::now() - started)
                           .count());
  BuildPlan effective = plan;
  if (!effective.profile_out.has_value() && effective.profilers != 0) {
    const path::Path base =
        bin.output_dir.value_or(root.join(path::DEFAULT_OUT_DIR));
    effective.profile_out =
        base.join("profiles")
            .join(std::string(bin.name) + "-" + effective.profile_stamp);
  }
  return execute(ctx, effective, exe_path, bin.name, args, announce,
                 announce_ctx, announce_built, build_ns);
}

}  // namespace pipeline
