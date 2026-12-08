// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "cli/check_command.h"

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cli/cli_config.h"
#include "cli/output.h"
#include "cli/result_code.h"
#include "cli/trace.h"
#include "codegen/target.h"
#include "diag/bag.h"
#include "fpag/base/result.h"
#include "ir/type.h"
#include "path/path.h"
#include "pipeline/artifact.h"
#include "pipeline/check.h"
#include "pipeline/pipeline_context.h"
#include "pkg/manifest.h"
#include "source/source.h"
#include "target/target.h"

namespace cli {

namespace {

ResultCode finish(const pipeline::CheckOutcome& result, Envelope& envelope) {
  envelope.status = Status::Ok;
  envelope.outcome = Outcome::Checked;
  envelope.file_count = result.file_count;
  envelope.module_count = result.module_count;
  envelope.function_count = result.function_count;
  return ResultCode::Success;
}

// One configuration of the check. `target` is the triple spelled on the
// command line (or that the manifest names), not the host fallback.
struct ConfigSpec {
  std::string triple;
  u32 width = 64;
};

ConfigSpec host_spec() {
  const codegen::Target host = codegen::host_target();
  const u32 width = host.width == ir::PointerWidth::W32 ? 32 : 64;
  return ConfigSpec{std::string(host.triple), width};
}

// Resolve the triples to check for this invocation, in the order the
// run reports them. An explicit `--target` list comes first, in the
// order given; `--all-targets` appends the targets the manifest
// declares (or the toolchain default set when it declares none),
// dropping duplicates. With neither, the host alone is checked.
//
// A manifest that is missing, unreadable, or rejected contributes
// nothing: an explicit `--target` list still stands on its own, and
// with no explicit targets the configuration falls back to the host,
// so the run reports the failure through the ordinary diagnostic path.
std::vector<ConfigSpec> resolve_check_targets(const CliConfig& config,
                                              pipeline::PipelineContext& host) {
  std::vector<ConfigSpec> out;
  const auto push = [&out](std::string_view triple) {
    ConfigSpec spec;
    if (triple == "host") {
      spec = host_spec();
    } else if (const target::Descriptor* d = target::find(triple)) {
      spec.triple = d->triple;
      spec.width = d->width_bits;
    } else {
      return;
    }
    for (const ConfigSpec& existing : out) {
      if (existing.triple == spec.triple) {
        return;
      }
    }
    out.push_back(std::move(spec));
  };
  for (const std::string& triple : config.target_list) {
    push(triple);
  }
  if (config.all_targets) {
    const std::string_view raw = config.input.empty()
                                     ? std::string_view{"."}
                                     : std::string_view{config.input};
    base::Result<path::Path, path::PathError> root_result =
        path::Path::from_native(raw);
    if (root_result.is_ok()) {
      const path::Path manifest_path =
          std::move(root_result).unwrap().join(pkg::MANIFEST_FILE_NAME);
      base::Result<source::FileId, source::SourceError> loaded =
          host.sources.load(manifest_path.as_view());
      if (loaded.is_ok()) {
        const source::FileId file = std::move(loaded).unwrap();
        const std::optional<std::string_view> bytes = host.sources.bytes(file);
        if (bytes.has_value()) {
          if (pkg::probe_manifest_kind(*bytes) == pkg::ManifestKind::Suite) {
            // A suite declares nothing; the default set is what it gets.
            for (const std::string_view triple :
                 target::DEFAULT_CHECK_TARGETS) {
              push(triple);
            }
            return out;
          }
          mem::Arena arena;
          arena.reserve(1u << 20);
          diag::DiagBag throwaway(arena, host.bag.language());
          base::Result<pkg::PackageManifest, diag::Reported> parsed =
              pkg::parse_manifest(*bytes, pkg::MANIFEST_FILE_NAME, file,
                                  throwaway, arena);
          if (parsed.is_ok()) {
            const pkg::PackageManifest manifest = std::move(parsed).unwrap();
            if (manifest.target_count == 0) {
              // The manifest named nothing; the toolchain default set is
              // what `--all-targets` means in that case.
              for (const std::string_view triple :
                   target::DEFAULT_CHECK_TARGETS) {
                push(triple);
              }
            } else {
              for (u32 i = 0; i < manifest.target_count; ++i) {
                push(manifest.targets[i]);
              }
            }
            return out;
          }
        }
      }
    }
    // Broken or missing manifest: nothing to add. With no explicit
    // `--target`, the fallback below yields the host alone, so the
    // diagnostic the pipeline reports is not repeated once per target.
  }
  if (out.empty()) {
    out.push_back(host_spec());
  }
  return out;
}

// Run the frontend over one configuration with a fresh context. The
// context moves into `owned` so the report's bag and sources stay valid
// for the envelope; the timestamps each config traced append to
// `trace`, which is the invocation's one capture.
ConfigReport run_config(
    const CliConfig& config,
    const std::string& triple,
    u32 width,
    std::vector<std::unique_ptr<pipeline::PipelineContext>>& owned,
    TraceCapture* trace) {
  auto ctx = std::make_unique<pipeline::PipelineContext>(config.language);
  TraceSession trace_session(*ctx, config.time_trace);
  ctx->jobs = config.jobs;
  ctx->target = codegen::Target{
      triple, width == 32 ? ir::PointerWidth::W32 : ir::PointerWidth::W64};
  ctx->no_cache = config.no_cache;
  ctx->allow_unsupported_targets = config.allow_unsupported_targets;
  ConfigReport report;
  report.target = triple;

  auto result = [&]() -> base::Result<pipeline::CheckOutcome, diag::Reported> {
    if (!config.file.empty()) {
      return pipeline::check_single_file(*ctx, config.file);
    }
    const std::string_view raw_input =
        config.input.empty() ? "." : config.input;
    base::Result<pipeline::ManifestProbe, diag::Reported> probe =
        pipeline::require_package_manifest(*ctx, raw_input, true);
    if (probe.is_err()) {
      return base::make_err(diag::Reported{});
    }
    pipeline::ManifestProbe found = std::move(probe).unwrap();
    const std::optional<std::string_view> manifest_bytes =
        ctx->sources.bytes(found.manifest);
    const bool suite =
        manifest_bytes.has_value() &&
        pkg::probe_manifest_kind(*manifest_bytes) == pkg::ManifestKind::Suite;
    return suite ? pipeline::check_suite(*ctx, found.root, found.manifest,
                                         found.manifest_name)
                 : pipeline::check_package(*ctx, found.root, found.manifest,
                                           found.manifest_name);
  }();

  TraceCapture capture = trace_session.take_events();
  if (trace != nullptr && !capture.events.empty()) {
    if (trace->profiler == nullptr) {
      trace->profiler = capture.profiler;
    }
    trace->events.insert(trace->events.end(), capture.events.begin(),
                         capture.events.end());
    trace->memory_samples.insert(trace->memory_samples.end(),
                                 capture.memory_samples.begin(),
                                 capture.memory_samples.end());
  }
  report.bag = &ctx->bag;
  report.sources = &ctx->sources;
  report.status = Status::Ok;
  if (result.is_err()) {
    report.status = Status::Error;
  } else {
    const pipeline::CheckOutcome outcome = std::move(result).unwrap();
    report.file_count = outcome.file_count;
    report.module_count = outcome.module_count;
    report.function_count = outcome.function_count;
  }
  owned.push_back(std::move(ctx));
  return report;
}

}  // namespace

ResultCode run_check(const CliConfig& config,
                     pipeline::PipelineContext& ctx,
                     Envelope& envelope) {
  TraceSession trace(ctx, config.time_trace);
  const ResultCode failed = ResultCode::CheckFailed;

  const std::vector<ConfigSpec> configs = resolve_check_targets(config, ctx);
  if (configs.size() <= 1) {
    // The single-configuration path is exactly what `check` has always
    // done, byte for byte: same context, same output shape.
    if (!configs.empty()) {
      const ConfigSpec& only = configs.front();
      ctx.target = codegen::Target{only.triple, only.width == 32
                                                    ? ir::PointerWidth::W32
                                                    : ir::PointerWidth::W64};
      ctx.allow_unsupported_targets = config.allow_unsupported_targets;
    }
    envelope.bag = &ctx.bag;
    envelope.sources = &ctx.sources;
    if (!config.file.empty()) {
      base::Result<pipeline::CheckOutcome, diag::Reported> result =
          pipeline::check_single_file(ctx, config.file);
      envelope.trace = trace.take_events();
      if (result.is_err()) {
        return failed;
      }
      return finish(std::move(result).unwrap(), envelope);
    }
    const std::string_view raw_input =
        config.input.empty() ? "." : config.input;
    base::Result<pipeline::ManifestProbe, diag::Reported> probe =
        pipeline::require_package_manifest(ctx, raw_input, true);
    if (probe.is_err()) {
      return failed;
    }
    pipeline::ManifestProbe found = std::move(probe).unwrap();
    const std::optional<std::string_view> manifest_bytes =
        ctx.sources.bytes(found.manifest);
    const bool suite =
        manifest_bytes.has_value() &&
        pkg::probe_manifest_kind(*manifest_bytes) == pkg::ManifestKind::Suite;
    base::Result<pipeline::CheckOutcome, diag::Reported> result =
        suite ? pipeline::check_suite(ctx, found.root, found.manifest,
                                      found.manifest_name)
              : pipeline::check_package(ctx, found.root, found.manifest,
                                        found.manifest_name);
    envelope.trace = trace.take_events();
    if (result.is_err()) {
      return failed;
    }
    return finish(std::move(result).unwrap(), envelope);
  }

  // Multiple configurations: each gets a fresh context, every one runs,
  // and the report carries all of them. The single `--time-trace`
  // capture is the concatenation of what each configuration recorded,
  // in the order the run happened.
  TraceCapture merged;
  std::vector<ConfigReport> reports;
  reports.reserve(configs.size());
  bool any_failed = false;
  for (const ConfigSpec& spec : configs) {
    ConfigReport report = run_config(config, spec.triple, spec.width,
                                     envelope.owned_contexts, &merged);
    if (report.status == Status::Error) {
      any_failed = true;
    }
    reports.push_back(std::move(report));
  }
  envelope.trace = std::move(merged);
  envelope.status = any_failed ? Status::Error : Status::Ok;
  envelope.outcome = Outcome::Checked;
  for (const ConfigReport& report : reports) {
    envelope.file_count += report.file_count;
    envelope.module_count += report.module_count;
    envelope.function_count += report.function_count;
  }
  envelope.configs = std::move(reports);
  return any_failed ? failed : ResultCode::Success;
}

}  // namespace cli
