// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "cli/build_command.h"

#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "cli/build_progress.h"
#include "cli/cli_config.h"
#include "cli/compile_command.h"
#include "cli/logger.h"
#include "cli/output.h"
#include "cli/result_code.h"
#include "cli/trace.h"
#include "diag/bag.h"
#include "diag/render.h"
#include "fpag/base/result.h"
#include "fpag/io/io_util.h"
#include "fpag/term/color_mode.h"
#include "fpag/term/color_style.h"
#include "fpag/term/console.h"
#include "i18n/messages.h"
#include "pipeline/artifact.h"
#include "pipeline/build.h"
#include "pipeline/build_plan.h"
#include "pipeline/link_options.h"
#include "pipeline/pipeline_context.h"
#include "pipeline/profile.h"
#include "pipeline/std_select.h"
#include "pkg/manifest.h"
#include "pkg/profile.h"
#include "pkg/toolchain.h"

namespace cli {

ResultCode run_build(const CliConfig& config,
                     pipeline::PipelineContext& ctx,
                     Envelope& envelope) {
  TraceSession trace(ctx, config.time_trace, config.time_trace_full);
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
    const pipeline::LinkOptions link =
        resolve_link_options(config, pkg::Toolchain{}, ctx.target.triple);
    base::Result<pipeline::BuildProfile, diag::Reported> resolved =
        pipeline::resolve_profile(
            pipeline::ProfileRequest{
                .name = config.profile,
                .name_origin = config.provenance.profile_origin,
                .on_panic = config.on_panic,
                .optimize = config.optimize,
                .overflow_checks = config.overflow_checks,
                .opt_overrides = config.opt_overrides},
            pkg::Profiles{}, ctx.bag);
    if (resolved.is_err() || ctx.bag.has_errors()) {
      return failed;
    }
    const pipeline::BuildProfile profile = std::move(resolved).unwrap();
    resolve_backend_options(config, ctx, profile);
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

  const std::string_view raw_dir = config.input.empty() ? "." : config.input;
  base::Result<pipeline::ManifestProbe, diag::Reported> probe =
      pipeline::require_package_manifest(ctx, raw_dir, false);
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
              .optimize = config.optimize,
              .overflow_checks = config.overflow_checks,
              .opt_overrides = config.opt_overrides},
          tables, ctx.bag);
  if (profile.is_err()) {
    return failed;
  }
  const pipeline::BuildProfile selected = std::move(profile).unwrap();
  resolve_backend_options(config, ctx, selected);
  const pipeline::BuildPlan plan{
      .profile = selected,
      .link = link,
  };
  // A suite directory builds every member; a package directory builds
  // itself.
  const std::optional<std::string_view> manifest_bytes =
      ctx.sources.bytes(found.manifest);
  const bool suite =
      manifest_bytes.has_value() &&
      pkg::probe_manifest_kind(*manifest_bytes) == pkg::ManifestKind::Suite;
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
      suite ? pipeline::build_suite(ctx, found.root, found.manifest,
                                    found.manifest_name, config.output, plan,
                                    config.emit, &progress_observer)
            : pipeline::build_package(ctx, found.root, found.manifest,
                                      found.manifest_name, config.output, plan,
                                      config.emit, &progress_observer);
  envelope.trace = trace.take_events();
  envelope.profile_name = std::string(config.profile);
  envelope.freestanding = ctx.freestanding;
  envelope.cache = ctx.cache_outcome;
  if (res.is_err() || ctx.bag.has_errors()) {
    // The build ran, so its receipt names the unit that failed: the
    // suite member in progress, or the package itself.
    if (suite) {
      std::string failed_member(progress.failed_member());
      if (failed_member.empty() && subject.has_value() &&
          progress.done() < subject->members.size()) {
        failed_member = subject->members[progress.done()];
      }
      if (!failed_member.empty()) {
        envelope.receipt_kind = ReceiptKind::Build;
        envelope.built_suite = true;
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
  envelope.built_suite = built.suite;
  envelope.built_count = built.count;
  envelope.link_sdk_path = ctx.link_sdk_path;
  envelope.status = Status::Ok;
  envelope.outcome = Outcome::Built;
  envelope.receipt_kind = ReceiptKind::Build;
  envelope.units_run = built.suite ? built.count : 1;
  return ResultCode::Success;
}

}  // namespace cli
