// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "cli/build_command.h"

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cli/build_progress.h"
#include "cli/cli_config.h"
#include "cli/compile_command.h"
#include "cli/logger.h"
#include "cli/output.h"
#include "cli/result_code.h"
#include "cli/targets.h"
#include "cli/trace.h"
#include "diag/bag.h"
#include "diag/render.h"
#include "fpag/base/result.h"
#include "fpag/io/io_util.h"
#include "fpag/term/color_mode.h"
#include "fpag/term/color_style.h"
#include "fpag/term/console.h"
#include "i18n/messages.h"
#include "ir/type.h"
#include "path/path.h"
#include "pipeline/artifact.h"
#include "pipeline/build.h"
#include "pipeline/build_plan.h"
#include "pipeline/cache.h"
#include "pipeline/link_options.h"
#include "pipeline/pipeline_context.h"
#include "pipeline/profile.h"
#include "pkg/manifest.h"
#include "pkg/profile.h"
#include "pkg/toolchain.h"
#include "source/source.h"

namespace cli {

namespace {

// Builds one configuration in a fresh context and reports it the way a
// check's configuration is reported: the context moves into `owned` so
// the report's bag and sources stay valid for the envelope, and the
// timestamps this config traced append to `trace`, the invocation's one
// capture. The per-member progress lines a project build produces stream
// as they happen; the run's own announce happened once, before any
// configuration ran.
ConfigReport run_config_build(
    const CliConfig& config,
    std::string_view root,
    const TargetSpec& spec,
    std::vector<std::unique_ptr<pipeline::PipelineContext>>& owned,
    TraceCapture* trace) {
  auto build_ctx = std::make_unique<pipeline::PipelineContext>(config.language);
  TraceSession trace_session(*build_ctx, config.records_trace());
  build_ctx->jobs = config.jobs;
  build_ctx->target =
      codegen::Target{spec.triple, spec.width == 32 ? ir::PointerWidth::W32
                                                    : ir::PointerWidth::W64};
  build_ctx->asm_syntax = config.asm_syntax;
  build_ctx->no_cache = config.no_cache;
  build_ctx->config_dir = config.config_dir;
  build_ctx->manifest = config.manifest;
  build_ctx->allow_unsupported_targets = config.allow_unsupported_targets;
  build_ctx->feature_list = config.feature_list;
  build_ctx->alias_list = config.alias_list;

  ConfigReport report;
  report.target = spec.triple;
  const auto started = std::chrono::steady_clock::now();
  base::Result<pipeline::BuildResult, diag::Reported> result =
      [&]() -> base::Result<pipeline::BuildResult, diag::Reported> {
    base::Result<path::Path, diag::Reported> acted =
        pipeline::manifest_directory(*build_ctx, root);
    if (acted.is_err()) {
      return base::make_err(diag::Reported{});
    }
    const path::Path raw_dir = std::move(acted).unwrap();
    base::Result<pipeline::ManifestProbe, diag::Reported> probe =
        pipeline::require_package_manifest(*build_ctx, raw_dir.as_view());
    if (probe.is_err()) {
      return base::make_err(diag::Reported{});
    }
    pipeline::ManifestProbe found = std::move(probe).unwrap();
    base::Result<pkg::Toolchain, diag::Reported> toolchain =
        pipeline::load_toolchain(*build_ctx, found.root);
    if (toolchain.is_err()) {
      return base::make_err(diag::Reported{});
    }
    const pkg::Toolchain tool = std::move(toolchain).unwrap();
    build_ctx->freestanding =
        config.freestanding || tool.freestanding || build_ctx->freestanding;
    const pipeline::LinkOptions link =
        resolve_link_options(config, tool, build_ctx->target.triple);
    base::Result<pkg::Profiles, diag::Reported> profiles =
        pipeline::load_profiles(*build_ctx, found.root);
    if (profiles.is_err()) {
      return base::make_err(diag::Reported{});
    }
    base::Result<pipeline::BuildProfile, diag::Reported> profile =
        pipeline::resolve_profile(
            pipeline::ProfileRequest{
                .name = config.profile,
                .name_origin = config.provenance.profile_origin,
                .on_panic = config.on_panic,
                .opt_level = effective_opt_level(config),
                .debug_info = config.debug_info,
                .overflow_checks = config.overflow_checks,
                .asserts = config.asserts,
                .opt_overrides = config.opt_overrides},
            std::move(profiles).unwrap(), build_ctx->bag);
    if (profile.is_err()) {
      return base::make_err(diag::Reported{});
    }
    const pipeline::BuildProfile selected = std::move(profile).unwrap();
    resolve_backend_options(config, *build_ctx, selected);
    apply_profile_facts(*build_ctx, selected);
    const pipeline::BuildPlan plan{
        .profile = selected,
        .link = link,
    };
    // A project directory builds every member; a package directory builds
    // itself.
    const std::optional<std::string_view> manifest_bytes =
        build_ctx->sources.bytes(found.manifest);
    const bool project =
        manifest_bytes.has_value() &&
        pkg::probe_manifest_kind(*manifest_bytes) == pkg::ManifestKind::Project;
    const term::ColorStyle style =
        term::console_color_style(term::Stream::Stderr, config.color_mode);
    const diag::RenderOptions announce_options{
        .color = style != term::ColorStyle::Off,
        .language = config.language,
    };
    FdSink err_sink{io::STDERR_FD};
    const Logger err{&FdSink::write, &err_sink};
    const BuildProgress progress{err, !config.json && !config.quiet,
                                 announce_options, false};
    const pipeline::BuildProgressObserver progress_observer =
        build_progress_observer(progress);
    return project
               ? pipeline::build_project(*build_ctx, found.root, found.manifest,
                                         found.manifest_name, config.output,
                                         plan, config.emit, &progress_observer)
               : pipeline::build_package(*build_ctx, found.root, found.manifest,
                                         found.manifest_name, config.output,
                                         plan, config.emit, &progress_observer);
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
  report.bag = &build_ctx->bag;
  report.sources = &build_ctx->sources;
  report.duration_ns = elapsed_ns_since(started);
  report.cache = build_ctx->cache_outcome;
  report.status = Status::Ok;
  if (result.is_err() || build_ctx->bag.has_errors()) {
    report.status = Status::Error;
  } else {
    const pipeline::BuildResult built = std::move(result).unwrap();
    report.output_path = built.output_path;
    const isize size = io::file_size(built.output_path);
    if (size > 0) {
      report.output_bytes = static_cast<u64>(size);
    }
  }
  owned.push_back(std::move(build_ctx));
  return report;
}

}  // namespace

ResultCode run_build(const CliConfig& config,
                     pipeline::PipelineContext& ctx,
                     Envelope& envelope) {
  TraceSession trace(ctx, config.records_trace());
  envelope.bag = &ctx.bag;
  ctx.asm_syntax = config.asm_syntax;
  envelope.sources = &ctx.sources;
  const ResultCode failed = ResultCode::BuildFailed;
  // Validation keeps single files out: `build` takes a package
  // directory, and `compile` takes the file.
  if (!config.file.empty()) {
    // `--file` builds one source with the command-line profile, the way
    // `compile` does, while honoring `--emit` and `--output`. A goal
    // package's manifest is not consulted; put the file in a package
    // and build it normally when that matters.
    base::Result<pipeline::StdSelection, diag::Reported> selected =
        compile_selection(config, ctx);
    if (selected.is_err() || ctx.bag.has_errors()) {
      return failed;
    }
    pipeline::StdSelection selection = std::move(selected).unwrap();
    ctx.freestanding = config.freestanding;
    ctx.no_cache = config.no_cache;
    ctx.allow_unsupported_targets = config.allow_unsupported_targets;
    ctx.feature_list = config.feature_list;
    ctx.alias_list = config.alias_list;
    const pipeline::LinkOptions link =
        resolve_link_options(config, pkg::Toolchain{}, ctx.target.triple);
    base::Result<pipeline::BuildProfile, diag::Reported> resolved =
        pipeline::resolve_profile(
            pipeline::ProfileRequest{
                .name = config.profile,
                .name_origin = config.provenance.profile_origin,
                .on_panic = config.on_panic,
                .opt_level = effective_opt_level(config),
                .debug_info = config.debug_info,
                .overflow_checks = config.overflow_checks,
                .asserts = config.asserts,
                .opt_overrides = config.opt_overrides},
            pkg::Profiles{}, ctx.bag);
    if (resolved.is_err() || ctx.bag.has_errors()) {
      return failed;
    }
    const pipeline::BuildProfile profile = std::move(resolved).unwrap();
    resolve_backend_options(config, ctx, profile);
    apply_profile_facts(ctx, profile);
    const pipeline::BuildPlan plan{
        .profile = profile,
        .link = link,
    };
    if (!config.json && !config.quiet) {
      const term::ColorStyle style =
          term::console_color_style(term::Stream::Stderr, config.color_mode);
      const diag::RenderOptions announce_options{
          .color = style != term::ColorStyle::Off,
          .language = config.language,
      };
      FdSink err_sink{io::STDERR_FD};
      const Logger err{&FdSink::write, &err_sink};
      announce(err, i18n::text<i18n::Key::CliVerbBuilding>(config.language),
               config.file, announce_options);
    }
    base::Result<std::string, diag::Reported> res = pipeline::build_single_file(
        ctx, config.file, config.output, plan, config.emit, selection);
    envelope.trace = trace.take_events();
    envelope.profile_name = std::string(config.profile);
    envelope.freestanding = ctx.freestanding;
    envelope.cache = ctx.cache_outcome;
    if (res.is_err() || ctx.bag.has_errors()) {
      envelope.receipt_kind = ReceiptKind::Build;
      envelope.units_run = 1;
      envelope.failed_units = {std::string(config.file)};
      return failed;
    }
    envelope.link_sdk_path = ctx.link_sdk_path;
    envelope.status = Status::Ok;
    envelope.outcome = Outcome::Built;
    envelope.receipt_kind = ReceiptKind::Build;
    envelope.units_run = 1;
    record_output(std::move(res).unwrap(), envelope);
    return ResultCode::Success;
  }

  // The targets this invocation builds, in report order: an explicit
  // `--target` list first, then `--all-targets`' set, duplicates
  // dropped.
  const std::vector<TargetSpec> configs =
      resolve_invocation_targets(config, ctx);
  const std::vector<std::string_view> roots = config.roots();
  if (roots.size() == 1 && configs.size() == 1) {
    // The single-root, single-configuration path adds only the
    // resolved triple to what `build` has always done: same context,
    // same report.
    const TargetSpec& only = configs.front();
    ctx.target =
        codegen::Target{only.triple, only.width == 32 ? ir::PointerWidth::W32
                                                      : ir::PointerWidth::W64};
    base::Result<path::Path, diag::Reported> acted =
        pipeline::manifest_directory(ctx, roots.front());
    if (acted.is_err()) {
      return failed;
    }
    const path::Path raw_dir = std::move(acted).unwrap();
    base::Result<pipeline::ManifestProbe, diag::Reported> probe =
        pipeline::require_package_manifest(ctx, raw_dir.as_view());
    if (probe.is_err()) {
      return failed;
    }
    pipeline::ManifestProbe found = std::move(probe).unwrap();

    base::Result<pkg::Toolchain, diag::Reported> toolchain =
        pipeline::load_toolchain(ctx, found.root);
    if (toolchain.is_err()) {
      return failed;
    }
    const pkg::Toolchain tool = std::move(toolchain).unwrap();
    ctx.freestanding =
        config.freestanding || tool.freestanding || ctx.freestanding;
    ctx.no_cache = config.no_cache;
    ctx.allow_unsupported_targets = config.allow_unsupported_targets;
    ctx.feature_list = config.feature_list;
    ctx.alias_list = config.alias_list;
    const pipeline::LinkOptions link =
        resolve_link_options(config, tool, ctx.target.triple);
    base::Result<pkg::Profiles, diag::Reported> profiles =
        pipeline::load_profiles(ctx, found.root);
    if (profiles.is_err()) {
      return failed;
    }
    const pkg::Profiles tables = std::move(profiles).unwrap();
    base::Result<pipeline::BuildProfile, diag::Reported> profile =
        pipeline::resolve_profile(
            pipeline::ProfileRequest{
                .name = config.profile,
                .name_origin = config.provenance.profile_origin,
                .on_panic = config.on_panic,
                .opt_level = effective_opt_level(config),
                .debug_info = config.debug_info,
                .overflow_checks = config.overflow_checks,
                .asserts = config.asserts,
                .opt_overrides = config.opt_overrides},
            tables, ctx.bag);
    if (profile.is_err()) {
      return failed;
    }
    const pipeline::BuildProfile selected = std::move(profile).unwrap();
    resolve_backend_options(config, ctx, selected);
    apply_profile_facts(ctx, selected);
    const pipeline::BuildPlan plan{
        .profile = selected,
        .link = link,
    };
    // A project directory builds every member; a package directory builds
    // itself.
    const std::optional<std::string_view> manifest_bytes =
        ctx.sources.bytes(found.manifest);
    const bool project =
        manifest_bytes.has_value() &&
        pkg::probe_manifest_kind(*manifest_bytes) == pkg::ManifestKind::Project;
    const std::optional<ManifestSubject> subject =
        manifest_subject(ctx, found, config.language);
    const term::ColorStyle style =
        term::console_color_style(term::Stream::Stderr, config.color_mode);
    const diag::RenderOptions announce_options{
        .color = style != term::ColorStyle::Off,
        .language = config.language,
    };
    FdSink err_sink{io::STDERR_FD};
    const Logger err{&FdSink::write, &err_sink};
    const BuildProgress progress{err, !config.json && !config.quiet,
                                 announce_options};
    const pipeline::BuildProgressObserver progress_observer =
        build_progress_observer(progress);
    base::Result<pipeline::BuildResult, diag::Reported> res =
        project ? pipeline::build_project(ctx, found.root, found.manifest,
                                          found.manifest_name, config.output,
                                          plan, config.emit, &progress_observer)
                : pipeline::build_package(
                      ctx, found.root, found.manifest, found.manifest_name,
                      config.output, plan, config.emit, &progress_observer);
    envelope.trace = trace.take_events();
    envelope.profile_name = std::string(config.profile);
    envelope.freestanding = ctx.freestanding;
    envelope.cache = ctx.cache_outcome;
    if (res.is_err() || ctx.bag.has_errors()) {
      // The build ran, so its receipt names the unit that failed: the
      // project member in progress, or the package itself.
      if (project) {
        std::string failed_member(progress.failed_member());
        if (failed_member.empty() && subject.has_value() &&
            progress.done() < subject->members.size()) {
          failed_member = subject->members[progress.done()];
        }
        if (!failed_member.empty()) {
          envelope.receipt_kind = ReceiptKind::Build;
          envelope.built_project = true;
          envelope.units_run = progress.done() + 1;
          envelope.failed_units = {std::move(failed_member)};
        }
      } else {
        std::string failed_name =
            subject.has_value() ? subject->name : std::string(progress.name());
        if (!failed_name.empty()) {
          envelope.receipt_kind = ReceiptKind::Build;
          envelope.units_run = 1;
          envelope.failed_units = {std::move(failed_name)};
        }
      }
      return failed;
    }
    pipeline::BuildResult built = std::move(res).unwrap();
    record_output(built.output_path, envelope);
    envelope.built_name = std::move(built.name);
    envelope.built_project = built.project;
    envelope.built_count = built.count;
    envelope.link_sdk_path = ctx.link_sdk_path;
    envelope.status = Status::Ok;
    envelope.outcome = Outcome::Built;
    envelope.receipt_kind = ReceiptKind::Build;
    envelope.units_run = built.project ? built.count : 1;
    return ResultCode::Success;
  }

  // Every root announces itself, then builds its configurations: each
  // pair builds in a fresh context and streams its unit line and
  // diagnostics before the next one starts, while every one still
  // runs. The trace capture is the concatenation of what each pair
  // recorded, in the order the run happened.
  const term::ColorStyle style =
      term::console_color_style(term::Stream::Stderr, config.color_mode);
  const diag::RenderOptions announce_options{
      .color = style != term::ColorStyle::Off,
      .language = config.language,
  };
  FdSink err_sink{io::STDERR_FD};
  const Logger err{&FdSink::write, &err_sink};
  const bool streaming_chatter = !config.json && !config.quiet;
  const auto stream_config = [&](const ConfigReport& report) {
    if (config.json) {
      return;
    }
    if (streaming_chatter) {
      report_unit(err, report.target, report.duration_ns,
                  report.status != Status::Ok, announce_options);
    }
    const std::string diagnostics =
        render_bag_diagnostics(*report.bag, *report.sources, announce_options);
    if (!diagnostics.empty()) {
      err.block(diagnostics);
    }
    envelope.diagnostics_streamed = true;
  };

  TraceCapture merged;
  std::vector<ConfigReport> reports;
  reports.reserve(roots.size() * configs.size());
  bool any_failed = false;
  envelope.cache = pipeline::CacheOutcome::Off;
  for (const std::string_view root : roots) {
    std::string subject(root.empty() ? "." : std::string(root));
    base::Result<path::Path, diag::Reported> acted =
        pipeline::manifest_directory(ctx, root);
    if (acted.is_ok()) {
      const path::Path raw_dir = std::move(acted).unwrap();
      base::Result<pipeline::ManifestProbe, diag::Reported> probe =
          pipeline::require_package_manifest(ctx, raw_dir.as_view());
      if (probe.is_ok()) {
        if (const std::optional<ManifestSubject> named = manifest_subject(
                ctx, std::move(probe).unwrap(), config.language)) {
          subject = named->display;
        }
      }
    }
    if (streaming_chatter) {
      const std::string headed =
          subject + " (" + std::to_string(configs.size()) + " " +
          std::string(i18n::text<i18n::Key::CliTargetPlural>(config.language)) +
          ")";
      announce(err, i18n::text<i18n::Key::CliVerbBuilding>(config.language),
               headed, announce_options);
    }
    for (const TargetSpec& spec : configs) {
      ConfigReport report = run_config_build(config, root, spec,
                                             envelope.owned_contexts, &merged);
      if (report.status != Status::Ok) {
        any_failed = true;
      }
      envelope.cache =
          pipeline::combine_cache_outcome(envelope.cache, report.cache);
      stream_config(report);
      reports.push_back(std::move(report));
    }
  }
  envelope.trace = std::move(merged);
  envelope.status = any_failed ? Status::Error : Status::Ok;
  envelope.outcome = Outcome::Built;
  envelope.receipt_kind = ReceiptKind::Build;
  envelope.units_run = reports.size();
  envelope.configs = std::move(reports);
  envelope.profile_name = std::string(config.profile);
  envelope.freestanding = config.freestanding;
  if (any_failed) {
    std::vector<std::string> failed_names;
    for (const ConfigReport& report : envelope.configs) {
      if (report.status != Status::Ok) {
        failed_names.push_back(report.target);
      }
    }
    envelope.failed_units = std::move(failed_names);
    return failed;
  }
  return ResultCode::Success;
}

}  // namespace cli
