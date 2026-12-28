// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "cli/check_command.h"

#include <algorithm>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cli/cli_config.h"
#include "cli/logger.h"
#include "cli/mod_scope.h"
#include "cli/output.h"
#include "cli/result_code.h"
#include "cli/targets.h"
#include "cli/trace.h"
#include "codegen/target.h"
#include "diag/bag.h"
#include "diag/render.h"
#include "fpag/base/result.h"
#include "fpag/io/io_util.h"
#include "fpag/term/color_style.h"
#include "fpag/term/console.h"
#include "i18n/messages.h"
#include "ir/type.h"
#include "path/path.h"
#include "pipeline/artifact.h"
#include "pipeline/check.h"
#include "pipeline/pipeline_context.h"
#include "pipeline/profile.h"
#include "pkg/manifest.h"
#include "pkg/profile.h"
#include "source/source.h"

namespace cli {

namespace {

ResultCode finish(const pipeline::CheckOutcome& result,
                  Envelope& envelope,
                  const CliConfig& config) {
  envelope.status = Status::Ok;
  envelope.outcome = Outcome::Checked;
  envelope.receipt_kind = ReceiptKind::Check;
  envelope.units_run = 1;
  envelope.profile_name = std::string(config.profile);
  envelope.freestanding = config.freestanding;
  envelope.file_count = result.file_count;
  envelope.module_count = result.module_count;
  envelope.function_count = result.function_count;
  return ResultCode::Success;
}

// A check parses under the profile it names (`debug`: the verb takes
// no profile flag), so a `#[when(profile.*)]` gate answers here as it
// would in the build that follows. The profile file beside the
// manifest (or an enclosing directory's) is the one consulted.
bool apply_check_profile_facts(pipeline::PipelineContext& ctx,
                               const CliConfig& config,
                               const path::Path& root) {
  base::Result<pkg::Profiles, diag::Reported> profiles =
      pipeline::load_profiles(ctx, root);
  if (profiles.is_err()) {
    return false;
  }
  base::Result<pipeline::BuildProfile, diag::Reported> profile =
      pipeline::resolve_profile(
          pipeline::ProfileRequest{.name = config.profile, .opt_overrides = {}},
          std::move(profiles).unwrap(), ctx.bag);
  if (profile.is_err()) {
    return false;
  }
  apply_profile_facts(ctx, std::move(profile).unwrap());
  return true;
}

// Run the frontend over one configuration of one root with a fresh
// context. The context moves into `owned` so the report's bag and
// sources stay valid for the envelope; the timestamps each config
// traced append to `trace`, which is the invocation's one capture.
ConfigReport run_config(
    const CliConfig& config,
    std::string_view root,
    const std::string& triple,
    u32 width,
    std::vector<std::unique_ptr<pipeline::PipelineContext>>& owned,
    TraceCapture* trace) {
  auto ctx = std::make_unique<pipeline::PipelineContext>(config.language);
  TraceSession trace_session(*ctx, config.records_trace());
  ctx->jobs = config.jobs;
  ctx->target = codegen::Target{
      triple, width == 32 ? ir::PointerWidth::W32 : ir::PointerWidth::W64};
  ctx->no_cache = config.no_cache;
  ctx->config_dir = config.config_dir;
  ctx->manifest = config.manifest;
  ctx->allow_unsupported_targets = config.allow_unsupported_targets;
  ctx->feature_list = config.feature_list;
  ctx->alias_list = config.alias_list;
  ConfigReport report;
  report.target = triple;

  const auto started = std::chrono::steady_clock::now();
  std::string manifest_root;
  auto result = [&]() -> base::Result<pipeline::CheckOutcome, diag::Reported> {
    base::Result<path::Path, diag::Reported> acted =
        pipeline::manifest_directory(*ctx, root);
    if (acted.is_err()) {
      return base::make_err(diag::Reported{});
    }
    const path::Path raw_input = std::move(acted).unwrap();
    base::Result<pipeline::ManifestProbe, diag::Reported> probe =
        pipeline::require_package_manifest(*ctx, raw_input.as_view());
    if (probe.is_err()) {
      return base::make_err(diag::Reported{});
    }
    pipeline::ManifestProbe found = std::move(probe).unwrap();
    manifest_root = std::string(found.root.as_view());
    if (!apply_check_profile_facts(*ctx, config, found.root)) {
      return base::make_err(diag::Reported{});
    }
    const std::optional<std::string_view> manifest_bytes =
        ctx->sources.bytes(found.manifest);
    const bool project =
        manifest_bytes.has_value() &&
        pkg::probe_manifest_kind(*manifest_bytes) == pkg::ManifestKind::Project;
    return project ? pipeline::check_project(*ctx, found.root, found.manifest,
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
  // A module scope must name modules the run actually read: an unknown
  // name is refused rather than left to narrow the report into
  // silence. The scope then keeps the named modules and everything
  // nested under them; the analysis itself was the whole package's,
  // which is what resolution needed.
  if (!config.mods.empty() && result.is_ok()) {
    if (!validate_mods(ctx->bag, package_modules(ctx->sources, manifest_root),
                       config.mods)) {
      report.status = Status::Error;
      report.bag = &ctx->bag;
      report.sources = &ctx->sources;
      report.duration_ns = elapsed_ns_since(started);
      owned.push_back(std::move(ctx));
      return report;
    }
    filter_bag_to_modules(ctx->bag, ctx->sources, config.mods);
  }
  report.bag = &ctx->bag;
  report.sources = &ctx->sources;
  report.duration_ns = elapsed_ns_since(started);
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
  TraceSession trace(ctx, config.records_trace());
  const ResultCode failed = ResultCode::CheckFailed;

  const std::vector<TargetSpec> configs =
      resolve_invocation_targets(config, ctx);
  const std::vector<std::string_view> roots = config.roots();
  // The announce and the per-configuration unit lines are narration:
  // quiet drops them. Diagnostics still stream to standard error while
  // they are produced; a JSON invocation carries them inside its
  // document instead, so nothing streams then.
  const bool streaming = !config.json;
  const bool streaming_chatter = streaming && !config.quiet;
  const term::ColorStyle style =
      term::console_color_style(term::Stream::Stderr, config.color_mode);
  const diag::RenderOptions options{
      .color = style != term::ColorStyle::Off,
      .language = config.language,
  };
  FdSink err_sink{io::STDERR_FD};
  const Logger err{&FdSink::write, &err_sink};
  // The announce always names its target count, the way a build's
  // does: one run of `check` is one target per line that follows, and
  // the noun is the flag's (`--target`), whichever selection filled it.
  const auto announce_check = [&](std::string_view subject, usize targets) {
    if (!streaming_chatter) {
      return;
    }
    std::string headed(subject);
    headed += " (";
    headed += std::to_string(targets);
    headed += ' ';
    headed +=
        targets == 1
            ? std::string(
                  i18n::text<i18n::Key::CliTargetSingular>(config.language))
            : std::string(
                  i18n::text<i18n::Key::CliTargetPlural>(config.language));
    headed += ')';
    announce(err, i18n::text<i18n::Key::CliVerbChecking>(config.language),
             headed, options);
  };
  const auto stream_config = [&](std::string_view name, u64 duration_ns,
                                 bool failed_config, const diag::DiagBag& bag,
                                 const source::SourceManager& sources) {
    if (!streaming) {
      return;
    }
    if (streaming_chatter) {
      report_unit(err, name, duration_ns, failed_config, options);
    }
    const std::string diagnostics =
        render_bag_diagnostics(bag, sources, options);
    if (!diagnostics.empty()) {
      err.block(diagnostics);
    }
    envelope.diagnostics_streamed = true;
  };

  if (roots.size() == 1 && configs.size() <= 1) {
    // The single-root, single-configuration path adds only the
    // announce, the unit line and the receipt to what `check` has
    // always done: same context on success, same diagnostics on
    // failure.
    std::string triple;
    if (!configs.empty()) {
      const TargetSpec& only = configs.front();
      ctx.target = codegen::Target{only.triple, only.width == 32
                                                    ? ir::PointerWidth::W32
                                                    : ir::PointerWidth::W64};
      ctx.allow_unsupported_targets = config.allow_unsupported_targets;
      ctx.feature_list = config.feature_list;
      ctx.alias_list = config.alias_list;
      triple = only.triple;
    } else {
      triple = std::string(ctx.target.triple);
    }
    envelope.bag = &ctx.bag;
    envelope.sources = &ctx.sources;
    const auto fail_receipt = [&](bool unit_ran) {
      if (!unit_ran) {
        return;
      }
      envelope.receipt_kind = ReceiptKind::Check;
      envelope.units_run = 1;
      envelope.profile_name = std::string(config.profile);
      envelope.freestanding = config.freestanding;
      envelope.failed_units = {triple};
    };
    base::Result<path::Path, diag::Reported> acted =
        pipeline::manifest_directory(ctx, roots.front());
    if (acted.is_err()) {
      return failed;
    }
    const path::Path raw_input = std::move(acted).unwrap();
    base::Result<pipeline::ManifestProbe, diag::Reported> probe =
        pipeline::require_package_manifest(ctx, raw_input.as_view());
    if (probe.is_err()) {
      return failed;
    }
    pipeline::ManifestProbe found = std::move(probe).unwrap();
    if (!apply_check_profile_facts(ctx, config, found.root)) {
      return failed;
    }
    const std::optional<ManifestSubject> subject =
        manifest_subject(ctx, found, config.language);
    announce_check(subject.has_value() ? std::string_view(subject->display)
                                       : raw_input.as_view(),
                   std::max<usize>(configs.size(), 1));
    const bool unit_ran = subject.has_value();
    const std::optional<std::string_view> manifest_bytes =
        ctx.sources.bytes(found.manifest);
    const bool project =
        manifest_bytes.has_value() &&
        pkg::probe_manifest_kind(*manifest_bytes) == pkg::ManifestKind::Project;
    const auto started = std::chrono::steady_clock::now();
    base::Result<pipeline::CheckOutcome, diag::Reported> result =
        project ? pipeline::check_project(ctx, found.root, found.manifest,
                                          found.manifest_name)
                : pipeline::check_package(ctx, found.root, found.manifest,
                                          found.manifest_name);
    const u64 duration_ns = elapsed_ns_since(started);
    envelope.trace = trace.take_events();
    // A module scope must name modules the run actually read: an
    // unknown name is refused rather than left to narrow the report
    // into silence. The scope then keeps the named modules and
    // everything nested under them; the analysis itself was the whole
    // package's, which is what resolution needed.
    if (!validate_mods(ctx.bag,
                       package_modules(ctx.sources, found.root.as_view()),
                       config.mods)) {
      fail_receipt(unit_ran);
      return failed;
    }
    filter_bag_to_modules(ctx.bag, ctx.sources, config.mods);
    stream_config(triple, duration_ns, result.is_err(), ctx.bag, ctx.sources);
    if (result.is_err()) {
      fail_receipt(unit_ran);
      return failed;
    }
    return finish(std::move(result).unwrap(), envelope, config);
  }

  // Every root announces itself, then runs its configurations: each
  // pair gets a fresh context and streams its unit line and
  // diagnostics before the next one starts, while every one still
  // runs. The single trace capture is the concatenation of what each
  // pair recorded, in the order the run happened.
  TraceCapture merged;
  std::vector<ConfigReport> reports;
  reports.reserve(roots.size() * configs.size());
  bool any_failed = false;
  for (const std::string_view root : roots) {
    std::string subject(root.empty() ? "." : std::string(root));
    base::Result<path::Path, diag::Reported> acted =
        pipeline::manifest_directory(ctx, root);
    if (acted.is_ok()) {
      const path::Path raw_input = std::move(acted).unwrap();
      base::Result<pipeline::ManifestProbe, diag::Reported> probe =
          pipeline::require_package_manifest(ctx, raw_input.as_view());
      if (probe.is_ok()) {
        pipeline::ManifestProbe found = std::move(probe).unwrap();
        if (const std::optional<ManifestSubject> named =
                manifest_subject(ctx, found, config.language)) {
          subject = named->display;
        }
      }
    }
    announce_check(subject, configs.size());
    for (const TargetSpec& spec : configs) {
      ConfigReport report = run_config(config, root, spec.triple, spec.width,
                                       envelope.owned_contexts, &merged);
      if (report.status == Status::Error) {
        any_failed = true;
      }
      stream_config(report.target, report.duration_ns,
                    report.status == Status::Error, *report.bag,
                    *report.sources);
      reports.push_back(std::move(report));
    }
  }
  envelope.trace = std::move(merged);
  envelope.status = any_failed ? Status::Error : Status::Ok;
  envelope.outcome = Outcome::Checked;
  envelope.receipt_kind = ReceiptKind::Check;
  envelope.units_run = reports.size();
  envelope.profile_name = std::string(config.profile);
  envelope.freestanding = config.freestanding;
  envelope.diagnostics_streamed = streaming;
  for (const ConfigReport& report : reports) {
    envelope.file_count += report.file_count;
    envelope.module_count += report.module_count;
    envelope.function_count += report.function_count;
  }
  envelope.configs = std::move(reports);
  return any_failed ? failed : ResultCode::Success;
}

}  // namespace cli
