// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "cli/lint_command.h"

#include <algorithm>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cli/cli_config.h"
#include "cli/mod_scope.h"
#include "cli/output.h"
#include "cli/result_code.h"
#include "cli/trace.h"
#include "diag/bag.h"
#include "diag/diagnostic.h"
#include "diag/span.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/io/io_util.h"
#include "i18n/messages.h"
#include "linter/config.h"
#include "linter/diag_code.h"
#include "linter/fix.h"
#include "linter/level.h"
#include "linter/lint.h"
#include "linter/rule.h"
#include "path/path.h"
#include "pipeline/artifact.h"
#include "pipeline/pipeline_context.h"
#include "pkg/manifest.h"
#include "text/suggest.h"

namespace cli {

namespace {

// How many times a fix run may rewrite and lint again. A repair can
// reveal another one, and two rules that disagree could rewrite each
// other; the cap turns the second case into a report rather than a loop
// that never ends.
constexpr u32 MAX_FIX_PASSES = 4;

enum class TargetKind : u8 { Package, Project };

// The invocation's target, held apart from the context that reads it:
// a fix pass builds a fresh context, so a file id cannot be carried
// between passes, but the root path and the manifest's own name can.
struct LintTarget {
  TargetKind kind = TargetKind::Package;
  // The canonical root spelling for a package or project. A path value is
  // rebuilt from it in each pass, so the target carries no path object
  // that a context would have to own.
  std::string root;
  std::string manifest_name;
};

// Resolves what the command was pointed at and loads the lint settings
// that belong to it: beside the working directory for a single file,
// beside the package or project manifest otherwise.
base::Result<LintTarget, diag::Reported> resolve_target(
    pipeline::PipelineContext& ctx,
    std::string_view root,
    linter::LintConfig* lint_config) {
  base::Result<path::Path, diag::Reported> acted =
      pipeline::manifest_directory(ctx, root);
  if (acted.is_err()) {
    return base::make_err(diag::Reported{});
  }
  const path::Path raw_input = std::move(acted).unwrap();
  base::Result<pipeline::ManifestProbe, diag::Reported> probe =
      pipeline::require_package_manifest(ctx, raw_input.as_view());
  if (probe.is_err()) {
    return base::make_err(diag::Reported{});
  }
  pipeline::ManifestProbe found = std::move(probe).unwrap();
  const std::optional<std::string_view> manifest_bytes =
      ctx.sources.bytes(found.manifest);
  const bool project =
      manifest_bytes.has_value() &&
      pkg::probe_manifest_kind(*manifest_bytes) == pkg::ManifestKind::Project;
  base::Result<linter::LintConfig, diag::Reported> loaded =
      linter::load_config(ctx, found.root);
  if (loaded.is_err()) {
    return base::make_err(diag::Reported{});
  }
  *lint_config = std::move(loaded).unwrap();
  LintTarget target;
  target.kind = project ? TargetKind::Project : TargetKind::Package;
  target.root = std::string(found.root.as_view());
  target.manifest_name = std::move(found.manifest_name);
  return base::make_ok(std::move(target));
}

// Lints the resolved target in one context. The package and project forms
// probe their manifest here rather than carrying the first pass's file
// id, which belongs to a context that has since been replaced.
base::Result<linter::LintOutcome, diag::Reported> lint_target(
    pipeline::PipelineContext& ctx,
    const LintTarget& target,
    const linter::LintConfig& config) {
  base::Result<pipeline::ManifestProbe, diag::Reported> probe =
      pipeline::require_package_manifest(ctx, target.root);
  if (probe.is_err()) {
    return base::make_err(diag::Reported{});
  }
  pipeline::ManifestProbe found = std::move(probe).unwrap();
  if (target.kind == TargetKind::Project) {
    return linter::lint_project(ctx, found.root, found.manifest,
                                found.manifest_name, config);
  }
  return linter::lint_package(ctx, found.root, found.manifest,
                              found.manifest_name, config);
}

struct AppliedFixes {
  u32 edits = 0;
  // A file could not be written. The loop stops, because the next pass
  // would read the unchanged file and propose the same repair again.
  bool failed = false;
};

// Writes one pass's repairs. A file the source manager named but the
// file system does not hold - a virtual source in a case - is skipped
// rather than reported. A file whose bytes cannot be read is reported
// and left alone: repairs are offsets into the bytes that were linted,
// and applying them over an empty read would write a file neither the
// rules nor the reader chose.
AppliedFixes apply_fixes(const std::vector<linter::FileEdits>& files,
                         diag::DiagBag& bag) {
  AppliedFixes applied;
  for (const linter::FileEdits& file : files) {
    if (!io::is_file(file.path)) {
      continue;
    }
    std::string original;
    if (!io::try_read_file(file.path, original)) {
      const u32 index = bag.emit<i18n::Key::LintFixReadFailed>(
          linter::LintCode::FixReadFailed, file.path);
      (void)index;
      continue;
    }
    const linter::EditOutcome edit = linter::apply_edits(original, file.edits);
    if (edit.applied == 0) {
      continue;
    }
    const std::span<const u8> bytes(
        reinterpret_cast<const u8*>(edit.text.data()), edit.text.size());
    if (!io::write_file(bytes, file.path)) {
      const u32 index = bag.emit<i18n::Key::LintFixWriteFailed>(
          linter::LintCode::FixWriteFailed, file.path);
      (void)index;
      applied.failed = true;
      return applied;
    }
    applied.edits += static_cast<u32>(edit.applied);
  }
  return applied;
}

// Rewrites each pass's repairs and lints again, up to the cap. The
// passes use throwaway contexts: their diagnostics describe bytes that
// no longer exist once a repair lands, so only their repairs are read.
// The caller runs the reporting pass on the context it keeps.
u32 run_fix_passes(pipeline::PipelineContext& ctx,
                   const LintTarget& target,
                   const linter::LintConfig& config,
                   diag::DiagBag& bag) {
  u32 fixed = 0;
  for (u32 pass = 0; pass < MAX_FIX_PASSES; ++pass) {
    pipeline::PipelineContext pass_ctx(ctx.bag.language());
    pass_ctx.jobs = ctx.jobs;
    pass_ctx.config_dir = ctx.config_dir;
    pass_ctx.manifest = ctx.manifest;
    pass_ctx.target = ctx.target;
    pass_ctx.backend = ctx.backend;
    pass_ctx.version = ctx.version;
    if (lint_target(pass_ctx, target, config).is_err()) {
      break;
    }
    const std::vector<linter::FileEdits> files =
        linter::collect_fixes(pass_ctx);
    if (files.empty()) {
      break;
    }
    // apply_fixes will re-read the bytes and truncate the path through
    // io::write_file. A writer cannot truncate a file that still has a
    // mapped section; fpag's widened FILE_SHARE_WRITE already admits
    // the open, but CreateFile still fails with ERROR_USER_MAPPED_FILE
    // (1224), so the mappings must be released here first.
    pass_ctx.sources.reset();
    const AppliedFixes applied = apply_fixes(files, bag);
    fixed += applied.edits;
    if (applied.failed || applied.edits == 0) {
      break;
    }
  }
  return fixed;
}

void finish(const linter::LintOutcome& result, Envelope& envelope) {
  envelope.status = Status::Ok;
  envelope.outcome = Outcome::Linted;
  envelope.receipt_kind = ReceiptKind::Lint;
  envelope.units_run = result.file_count;
  envelope.file_count = result.file_count;
  envelope.module_count = result.module_count;
  envelope.lint_count = result.warning_count + result.error_count;
}

// Applies the command-line level overrides to the resolved table. A
// name that matches no rule is the same typo lint.toml would report.
// Deny is applied last, so a rule that two flags name is the loudest.
bool apply_overrides(const CliConfig& config,
                     linter::LintConfig& lint_config,
                     diag::DiagBag& bag) {
  const auto apply = [&](const std::vector<std::string_view>& names,
                         linter::LintLevel level) {
    for (const std::string_view name : names) {
      if (!linter::apply_override(lint_config, name, level)) {
        diag::DiagnosticBuilder builder =
            bag.build<i18n::Key::LintCliUnknownRule>(
                linter::LintCode::ConfigSemanticError, name);
        // A flag names no file, so the closest rule rides a note.
        if (const std::optional<std::string_view> candidate =
                text::best_match(name, linter::rule_ids());
            candidate.has_value()) {
          builder.note<i18n::Key::LintDidYouMean>(*candidate);
        }
        (void)builder.emit();
        return false;
      }
    }
    return true;
  };
  return apply(config.lint_allow, linter::LintLevel::Allow) &&
         apply(config.lint_warn, linter::LintLevel::Warn) &&
         apply(config.lint_deny, linter::LintLevel::Deny);
}

// The exit code a finished lint run takes: a denied finding is an error
// in the bag, and the verb fails when it has one. The command still
// filled the envelope, so the counts are reported either way.
ResultCode lint_result_code(const pipeline::PipelineContext& ctx) {
  if (ctx.bag.has_errors()) {
    return ResultCode::LintFailed;
  }
  return ResultCode::Success;
}

// Names every file an error diagnostic sits in, in the order the bag
// reports them. An error with no span names no file and stays a
// diagnostic only.
void note_failed_files(const pipeline::PipelineContext& ctx,
                       Envelope& envelope) {
  ctx.bag.for_each([&](const diag::Diagnostic& diagnostic) {
    const std::optional<diag::Span> primary = diagnostic.primary_text_span();
    if (diagnostic.severity != diag::Severity::Error || !primary.has_value()) {
      return;
    }
    const std::optional<std::string_view> name =
        ctx.sources.name(primary->file);
    if (!name.has_value()) {
      return;
    }
    const std::string file(*name);
    if (std::find(envelope.failed_units.begin(), envelope.failed_units.end(),
                  file) == envelope.failed_units.end()) {
      envelope.failed_units.push_back(file);
    }
  });
}

// The rule table as text, one rule per line: the id, its default level,
// and the summary. The id column is padded so a reader can scan the
// levels down a terminal.
std::string rules_text() {
  const std::span<const linter::Rule> rules = linter::all_rules();
  usize width = 0;
  for (const linter::Rule& rule : rules) {
    width = std::max(width, rule.id.size());
  }
  std::string out;
  for (const linter::Rule& rule : rules) {
    out += rule.id;
    out.append(width - rule.id.size(), ' ');
    out += "  ";
    out += linter::lint_level_name(rule.default_level);
    out += "  ";
    out += rule.summary;
    out += '\n';
  }
  return out;
}

// The same table as one JSON document. Rule ids, levels, and summaries
// are compile-time ASCII holding no character JSON escapes, so the
// fields are written directly.
std::string rules_json() {
  std::string out = R"({"version":1,"rules":[)";
  bool first = true;
  for (const linter::Rule& rule : linter::all_rules()) {
    if (!first) {
      out += ',';
    }
    first = false;
    out += R"({"id":")";
    out += rule.id;
    out += R"(","default":")";
    out += linter::lint_level_name(rule.default_level);
    out += R"(","summary":")";
    out += rule.summary;
    out += R"("})";
  }
  out += "]}";
  return out;
}

}  // namespace

ResultCode run_lint(const CliConfig& config,
                    pipeline::PipelineContext& ctx,
                    Envelope& envelope) {
  TraceSession trace(ctx, config.records_trace());
  envelope.bag = &ctx.bag;
  envelope.sources = &ctx.sources;

  // The listing reads no package, so it answers before a target is
  // resolved. It writes its own result, so the reporter adds nothing
  // after it on standard output.
  if (config.lint_list_rules) {
    const std::string listing = config.json ? rules_json() : rules_text();
    io::write(io::STDOUT_FD, listing.data(), listing.size());
    envelope.status = Status::Ok;
    envelope.outcome = Outcome::Piped;
    return ResultCode::Success;
  }

  const std::vector<std::string_view> roots = config.roots();

  if (roots.size() == 1) {
    linter::LintConfig lint_config{};
    base::Result<LintTarget, diag::Reported> target =
        resolve_target(ctx, roots.front(), &lint_config);
    if (target.is_err()) {
      return ResultCode::LintFailed;
    }
    const LintTarget resolved = std::move(target).unwrap();
    if (!apply_overrides(config, lint_config, ctx.bag)) {
      return ResultCode::LintFailed;
    }
    // The run-mode flags are additive: the file can turn either on and
    // the command line adds to it.
    lint_config.deny_warnings =
        lint_config.deny_warnings || config.lint_deny_warnings;
    lint_config.borrow_checks =
        lint_config.borrow_checks && !config.lint_no_borrow_checks;

    u32 fixed = 0;
    if (config.lint_fix) {
      fixed = run_fix_passes(ctx, resolved, lint_config, ctx.bag);
    }

    base::Result<linter::LintOutcome, diag::Reported> result =
        lint_target(ctx, resolved, lint_config);
    envelope.trace = trace.take_events();
    // A module scope must name modules the run actually read: an
    // unknown name is refused rather than left to narrow the report
    // into silence. The scope then keeps the named modules and
    // everything nested under them; the lint itself was the whole
    // project's, which is what a project's rules need.
    if (!validate_mods(ctx.bag, package_modules(ctx.sources, resolved.root),
                       config.mods)) {
      envelope.fix_count = fixed;
      return ResultCode::LintFailed;
    }
    filter_bag_to_modules(ctx.bag, ctx.sources, config.mods);
    // The repairs landed even if the final pass found a new error, so
    // the count is recorded before the failure is returned.
    envelope.fix_count = fixed;
    if (result.is_err()) {
      return ResultCode::LintFailed;
    }
    finish(std::move(result).unwrap(), envelope);
    if (ctx.bag.has_errors()) {
      note_failed_files(ctx, envelope);
    }
    return lint_result_code(ctx);
  }

  // Several roots: each resolves its own settings, lints in the shared
  // context, and adds its counts to the run's. A root that cannot be
  // resolved or linted stops the run there, with the earlier roots'
  // findings already in the bag. A module scope never reaches here:
  // validation refuses it beside a second directory.
  envelope.trace = trace.take_events();
  envelope.status = Status::Ok;
  envelope.outcome = Outcome::Linted;
  envelope.receipt_kind = ReceiptKind::Lint;
  for (const std::string_view root : roots) {
    linter::LintConfig lint_config{};
    base::Result<LintTarget, diag::Reported> target =
        resolve_target(ctx, root, &lint_config);
    if (target.is_err()) {
      return ResultCode::LintFailed;
    }
    const LintTarget resolved = std::move(target).unwrap();
    if (!apply_overrides(config, lint_config, ctx.bag)) {
      return ResultCode::LintFailed;
    }
    lint_config.deny_warnings =
        lint_config.deny_warnings || config.lint_deny_warnings;
    lint_config.borrow_checks =
        lint_config.borrow_checks && !config.lint_no_borrow_checks;
    if (config.lint_fix) {
      envelope.fix_count += run_fix_passes(ctx, resolved, lint_config, ctx.bag);
    }
    base::Result<linter::LintOutcome, diag::Reported> result =
        lint_target(ctx, resolved, lint_config);
    if (result.is_err()) {
      return ResultCode::LintFailed;
    }
    const linter::LintOutcome outcome = std::move(result).unwrap();
    envelope.units_run += outcome.file_count;
    envelope.file_count += outcome.file_count;
    envelope.module_count += outcome.module_count;
    envelope.lint_count += outcome.warning_count + outcome.error_count;
  }
  if (ctx.bag.has_errors()) {
    note_failed_files(ctx, envelope);
  }
  return lint_result_code(ctx);
}

}  // namespace cli
