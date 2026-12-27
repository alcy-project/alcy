// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pipeline/check.h"

#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "analyzer/resolve.h"
#include "diag/bag.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/debug/profiler/profile_scope.h"
#include "i18n/messages.h"
#include "path/path.h"
#include "pipeline/artifact.h"
#include "pipeline/diag_code.h"
#include "pipeline/frontend.h"
#include "pipeline/pipeline_context.h"
#include "pipeline/std_select.h"
#include "pkg/manifest.h"
#include "source/source.h"

namespace pipeline {

namespace {

base::Result<CheckOutcome, diag::Reported> fail() {
  return base::make_err(diag::Reported{});
}

}  // namespace

base::Result<CheckOutcome, diag::Reported> finish_check(
    PipelineContext& ctx,
    analyzer::ModuleTree tree,
    usize file_count) {
  base::Result<FrontendOutput, diag::Reported> out = run_frontend(ctx, tree);
  if (out.is_err() || ctx.bag.has_errors()) {
    return fail();
  }
  FrontendOutput done = std::move(out).unwrap();
  return base::make_ok(CheckOutcome{
      .file_count = file_count,
      .module_count = done.module_count,
      .function_count = done.function_count,
  });
}

base::Result<CheckOutcome, diag::Reported> check_single_file(
    PipelineContext& ctx,
    std::string_view input) {
  base::Result<source::FileId, source::SourceError> file = [&] {
    PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(ctx.profiler, "load", "frontend");
    return ctx.sources.load(input);
  }();
  if (file.is_err()) {
    const source::SourceError reason = std::move(file).unwrap_err();
    if (reason == source::SourceError::NotFound) {
      const u32 index = ctx.bag.emit<i18n::Key::PipelineNoSuchFile>(
          DiagCode::NoSuchFile, input);
      (void)index;
    } else if (reason == source::SourceError::NotRegular) {
      const u32 index = ctx.bag.emit<i18n::Key::PipelineSourceNotRegular>(
          DiagCode::SourceNotRegular, input);
      (void)index;
    } else {
      const u32 index =
          ctx.bag.emit<i18n::Key::PipelineCannotRead>(DiagCode::IoError, input);
      (void)index;
    }
    return fail();
  }
  return check_root(ctx, std::move(file).unwrap());
}

base::Result<CheckOutcome, diag::Reported> check_source(
    PipelineContext& ctx,
    std::string_view name,
    std::string_view bytes) {
  return check_root(ctx, ctx.sources.add_virtual(name, bytes));
}

// Single-file checks name the whole project: there is no manifest to
// select from, and no flags to narrow it with. A file that is one of the
// project's own sources checks as the member it is.
base::Result<CheckOutcome, diag::Reported> check_root(PipelineContext& ctx,
                                                      source::FileId root) {
  return check_root_selected(ctx, root, full_std_selection());
}

base::Result<CheckOutcome, diag::Reported> check_root_selected(
    PipelineContext& ctx,
    source::FileId root,
    const StdSelection& selection) {
  base::Result<analyzer::ModuleTree, diag::Reported> tree =
      front_end_root(ctx, root, selection);
  if (tree.is_err()) {
    return fail();
  }
  base::Result<CheckOutcome, diag::Reported> outcome =
      finish_check(ctx, std::move(tree).unwrap(), 1);
  // The checker names a place once per instruction that reads it, so one
  // move under a match reaches a reader as one finding per arm; the
  // package entry point collapses those repeats, and a file named alone
  // has to read the same.
  ctx.bag.dedup();
  return outcome;
}

base::Result<CheckOutcome, diag::Reported> check_package(
    PipelineContext& ctx,
    const path::Path& root,
    source::FileId manifest_file,
    std::string_view manifest_name) {
  base::Result<std::vector<Artifact>, diag::Reported> targets =
      resolve_artifacts(ctx, root, manifest_file, manifest_name,
                        ArtifactScope::All);
  if (targets.is_err() || ctx.bag.has_errors()) {
    return fail();
  }
  std::vector<Artifact> resolved = std::move(targets).unwrap();
  // Every target draws on the same module selection but roots a different
  // tree, and `package::` resolves at the root: an error in one tree is
  // invisible from another, so every tree is analyzed. A tree that
  // follows a failed one still reports its own analysis. Identical
  // findings from shared modules collapse below into one rendering.
  bool ok = true;
  bool have_outcome = false;
  CheckOutcome outcome{};
  for (Artifact& target : resolved) {
    base::Result<CheckOutcome, diag::Reported> one =
        finish_check(ctx, target.tree, target.file_count);
    if (one.is_err() || ctx.bag.has_errors()) {
      ok = false;
      continue;
    }
    // A binary needs an entry point: without one the program reaches
    // the linker, whose "Linking failed" names the tool rather than the
    // missing declaration.
    if (!check_entry_point(ctx, target)) {
      ok = false;
      continue;
    }
    // Every tree counts the same selection, so the first success
    // measures the package; summing would count its files twice.
    if (!have_outcome) {
      outcome = std::move(one).unwrap();
      have_outcome = true;
    }
  }
  ctx.bag.dedup();
  if (!ok || ctx.bag.has_errors()) {
    return fail();
  }
  return base::make_ok(outcome);
}

base::Result<CheckOutcome, diag::Reported> check_project(
    PipelineContext& ctx,
    const path::Path& root,
    source::FileId manifest_file,
    std::string_view manifest_name) {
  const std::optional<std::string_view> bytes =
      ctx.sources.bytes(manifest_file);
  if (!bytes.has_value()) {
    const u32 index = ctx.bag.emit<i18n::Key::PipelineManifestNotLoaded>(
        DiagCode::IoError, manifest_name);
    (void)index;
    return base::make_err(diag::Reported{});
  }
  base::Result<pkg::ProjectManifest, diag::Reported> parsed =
      pkg::parse_project_manifest(*bytes, manifest_name, manifest_file, ctx.bag,
                                  ctx.arena);
  if (parsed.is_err()) {
    return base::make_err(diag::Reported{});
  }
  const pkg::ProjectManifest project = std::move(parsed).unwrap();
  base::Result<void, pkg::ProjectError> verified =
      pkg::verify_project_manifest(project);
  if (verified.is_err()) {
    pkg::report_project_error(std::move(verified).unwrap_err(), manifest_name,
                              ctx.bag);
    return base::make_err(diag::Reported{});
  }
  if (project.package_count == 0) {
    const u32 index = ctx.bag.emit<i18n::Key::PipelineProjectEmpty>(
        DiagCode::NoTargets, manifest_name);
    (void)index;
    return base::make_err(diag::Reported{});
  }
  CheckOutcome total{0, 0, 0};
  for (u32 i = 0; i < project.package_count; ++i) {
    base::Result<ManifestProbe, diag::Reported> probe =
        require_package_manifest(ctx, root.join(project.packages[i]).as_view(),
                                 false);
    if (probe.is_err()) {
      return base::make_err(diag::Reported{});
    }
    ManifestProbe member = std::move(probe).unwrap();
    base::Result<CheckOutcome, diag::Reported> one =
        check_package(ctx, member.root, member.manifest, member.manifest_name);
    if (one.is_err() || ctx.bag.has_errors()) {
      return base::make_err(diag::Reported{});
    }
    const CheckOutcome counted = std::move(one).unwrap();
    total.file_count += counted.file_count;
    total.module_count += counted.module_count;
    total.function_count += counted.function_count;
  }
  return base::make_ok(total);
}

}  // namespace pipeline
