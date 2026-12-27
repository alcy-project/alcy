// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "linter/lint.h"

#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "analyzer/resolve.h"
#include "analyzer/types.h"
#include "diag/bag.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "i18n/messages.h"
#include "linter/config.h"
#include "linter/engine.h"
#include "linter/lint.h"
#include "path/path.h"
#include "pipeline/artifact.h"
#include "pipeline/config_lookup.h"
#include "pipeline/diag_code.h"
#include "pipeline/frontend.h"
#include "pipeline/pipeline_context.h"
#include "pipeline/std_select.h"
#include "pkg/config.h"
#include "pkg/manifest.h"
#include "source/source.h"

namespace linter {

namespace {

base::Result<LintOutcome, diag::Reported> fail() {
  return base::make_err(diag::Reported{});
}

// Reports a file the linter could not load the way the single-file
// check reports one, so the two verbs name the same failure the same
// way.
base::Result<LintOutcome, diag::Reported> report_load_failure(
    diag::DiagBag& bag,
    source::SourceError reason,
    std::string_view target) {
  if (reason == source::SourceError::NotFound) {
    const u32 index = bag.emit<i18n::Key::PipelineNoSuchFile>(
        pipeline::DiagCode::NoSuchFile, target);
    (void)index;
  } else if (reason == source::SourceError::NotRegular) {
    const u32 index = bag.emit<i18n::Key::PipelineSourceNotRegular>(
        pipeline::DiagCode::SourceNotRegular, target);
    (void)index;
  } else {
    const u32 index = bag.emit<i18n::Key::PipelineCannotRead>(
        pipeline::DiagCode::IoError, target);
    (void)index;
  }
  return fail();
}

// The shared tail of the two single-file entries: everything from a
// loaded root file onwards, which does not care where the bytes came
// from.
base::Result<LintOutcome, diag::Reported> lint_root(
    pipeline::PipelineContext& ctx,
    source::FileId root,
    const LintConfig& config) {
  base::Result<analyzer::ModuleTree, diag::Reported> tree =
      pipeline::front_end_root(ctx, root, pipeline::full_std_selection());
  if (tree.is_err() || ctx.bag.has_errors()) {
    return fail();
  }
  return lint_tree(ctx, std::move(tree).unwrap(), config, 1);
}

}  // namespace

base::Result<LintOutcome, diag::Reported> lint_tree(
    pipeline::PipelineContext& ctx,
    const analyzer::ModuleTree& tree,
    const LintConfig& config,
    usize file_count) {
  base::Result<analyzer::CheckedPackage, diag::Reported> checked =
      pipeline::analyze_tree(ctx, tree);
  if (checked.is_err() || ctx.bag.has_errors()) {
    return fail();
  }
  analyzer::CheckedPackage package = std::move(checked).unwrap();
  const usize staged = package.tree.staged_modules;
  const usize module_count =
      package.modules.size() > staged ? package.modules.size() - staged : 0;
  const LintStats stats = run_lints(ctx, package, config);
  if (!config.borrow_checks) {
    return base::make_ok(LintOutcome{.file_count = file_count,
                                     .module_count = module_count,
                                     .warning_count = stats.warnings,
                                     .error_count = stats.errors});
  }
  // Lowering and the borrow check run after the rules so a program the
  // compiler would refuse is not reported lint-clean. Their errors are
  // new; the findings already in the bag are not theirs to judge.
  base::Result<pipeline::FrontendOutput, diag::Reported> finished =
      pipeline::finish_frontend(ctx, std::move(package));
  if (finished.is_err()) {
    return fail();
  }
  const pipeline::FrontendOutput out = std::move(finished).unwrap();
  return base::make_ok(LintOutcome{.file_count = file_count,
                                   .module_count = out.module_count,
                                   .warning_count = stats.warnings,
                                   .error_count = stats.errors});
}

base::Result<LintConfig, diag::Reported> load_config(
    pipeline::PipelineContext& ctx,
    const path::Path& package_root) {
  const path::Path path =
      package_root.join(pkg::CONFIG_DIR_NAME).join(LINT_FILE_NAME);
  base::Result<std::optional<source::FileId>, diag::Reported> found =
      pipeline::load_config_file(ctx, package_root, LINT_FILE_NAME);
  if (found.is_err()) {
    return base::make_err(std::move(found).unwrap_err());
  }
  std::optional<source::FileId> file = std::move(found).unwrap();
  if (!file.has_value()) {
    // An absent file is the defaults, and an empty TOML document parses
    // to exactly those, so the two need no second path.
    return parse_lint_config("", path.as_view(), source::UNKNOWN_FILE, ctx.bag,
                             ctx.arena);
  }
  const source::FileId loaded = *file;
  const std::optional<std::string_view> bytes = ctx.sources.bytes(loaded);
  if (!bytes.has_value()) {
    return parse_lint_config("", path.as_view(), loaded, ctx.bag, ctx.arena);
  }
  return parse_lint_config(*bytes, path.as_view(), loaded, ctx.bag, ctx.arena);
}

base::Result<LintOutcome, diag::Reported> lint_single_file(
    pipeline::PipelineContext& ctx,
    std::string_view target,
    const LintConfig& config) {
  base::Result<source::FileId, source::SourceError> file =
      ctx.sources.load(target);
  if (file.is_err()) {
    return report_load_failure(ctx.bag, std::move(file).unwrap_err(), target);
  }
  return lint_root(ctx, std::move(file).unwrap(), config);
}

base::Result<LintOutcome, diag::Reported> lint_source(
    pipeline::PipelineContext& ctx,
    std::string_view name,
    std::string_view bytes,
    const LintConfig& config) {
  return lint_root(ctx, ctx.sources.add_virtual(name, bytes), config);
}

base::Result<LintOutcome, diag::Reported> lint_package(
    pipeline::PipelineContext& ctx,
    const path::Path& root,
    source::FileId manifest_file,
    std::string_view manifest_name,
    const LintConfig& config) {
  base::Result<std::vector<pipeline::Artifact>, diag::Reported> targets =
      pipeline::resolve_artifacts(ctx, root, manifest_file, manifest_name,
                                  pipeline::ArtifactScope::All);
  if (targets.is_err() || ctx.bag.has_errors()) {
    return fail();
  }
  std::vector<pipeline::Artifact> resolved = std::move(targets).unwrap();
  LintOutcome total{};
  bool ok = true;
  for (pipeline::Artifact& target : resolved) {
    base::Result<analyzer::CheckedPackage, diag::Reported> checked =
        pipeline::analyze_tree(ctx, target.tree);
    if (checked.is_err() || ctx.bag.has_errors()) {
      ok = false;
      continue;
    }
    analyzer::CheckedPackage package = std::move(checked).unwrap();
    const usize staged = package.tree.staged_modules;
    const usize module_count =
        package.modules.size() > staged ? package.modules.size() - staged : 0;
    const LintStats stats = run_lints(ctx, package, config);
    total.file_count += target.file_count;
    total.warning_count += stats.warnings;
    total.error_count += stats.errors;
    if (!config.borrow_checks) {
      total.module_count += module_count;
      continue;
    }
    base::Result<pipeline::FrontendOutput, diag::Reported> finished =
        pipeline::finish_frontend(ctx, std::move(package));
    if (finished.is_err()) {
      ok = false;
      continue;
    }
    total.module_count += std::move(finished).unwrap().module_count;
  }
  // Several targets analyze shared modules, so one finding can be
  // reported once per tree; the run renders it once.
  ctx.bag.dedup();
  if (!ok) {
    return fail();
  }
  return base::make_ok(total);
}

base::Result<LintOutcome, diag::Reported> lint_project(
    pipeline::PipelineContext& ctx,
    const path::Path& root,
    source::FileId manifest_file,
    std::string_view manifest_name,
    const LintConfig& config) {
  const std::optional<std::string_view> bytes =
      ctx.sources.bytes(manifest_file);
  if (!bytes.has_value()) {
    const u32 index = ctx.bag.emit<i18n::Key::PipelineManifestNotLoaded>(
        pipeline::DiagCode::IoError, manifest_name);
    (void)index;
    return fail();
  }
  base::Result<pkg::ProjectManifest, diag::Reported> parsed =
      pkg::parse_project_manifest(*bytes, manifest_name, manifest_file, ctx.bag,
                                  ctx.arena);
  if (parsed.is_err()) {
    return fail();
  }
  const pkg::ProjectManifest project = std::move(parsed).unwrap();
  base::Result<void, pkg::ProjectError> verified =
      pkg::verify_project_manifest(project);
  if (verified.is_err()) {
    pkg::report_project_error(std::move(verified).unwrap_err(), manifest_name,
                              ctx.bag);
    return fail();
  }
  if (project.package_count == 0) {
    const u32 index = ctx.bag.emit<i18n::Key::PipelineProjectEmpty>(
        pipeline::DiagCode::NoTargets, manifest_name);
    (void)index;
    return fail();
  }
  LintOutcome total{};
  for (u32 i = 0; i < project.package_count; ++i) {
    base::Result<pipeline::ManifestProbe, diag::Reported> probe =
        pipeline::require_package_manifest(
            ctx, root.join(project.packages[i]).as_view(), false);
    if (probe.is_err()) {
      return fail();
    }
    pipeline::ManifestProbe member = std::move(probe).unwrap();
    base::Result<LintOutcome, diag::Reported> one = lint_package(
        ctx, member.root, member.manifest, member.manifest_name, config);
    if (one.is_err()) {
      return fail();
    }
    const LintOutcome counted = std::move(one).unwrap();
    total.file_count += counted.file_count;
    total.module_count += counted.module_count;
    total.warning_count += counted.warning_count;
    total.error_count += counted.error_count;
  }
  return base::make_ok(total);
}

}  // namespace linter
