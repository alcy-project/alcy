// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pipeline/profile.h"

#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "diag/bag.h"
#include "diag/origin.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/debug/profiler/profile_scope.h"
#include "i18n/messages.h"
#include "opt/options.h"
#include "path/path.h"
#include "pipeline/config_lookup.h"
#include "pipeline/diag_code.h"
#include "pipeline/pipeline_context.h"
#include "pkg/config.h"
#include "pkg/profile.h"
#include "source/source.h"
#include "text/suggest.h"

namespace pipeline {

namespace {

// What `release` sets before any table or flag speaks. Every other
// profile, built-in `debug` and the file's own alike, starts from
// nothing: a custom profile never inherits the release profile's
// values, and says `optimize = true` itself.
pkg::ProfileSettings builtin_base(std::string_view name) {
  if (name == "release") {
    return pkg::ProfileSettings{
        .optimize = true, .overflow_checks = false, .opt_overrides = {}};
  }
  return pkg::ProfileSettings{};
}

bool is_builtin(std::string_view name) {
  return name == "debug" || name == "release";
}

// The profile the requested name could have meant: the built-ins and
// every table the profile file declares.
std::optional<std::string_view> closest_profile(std::string_view name,
                                                const pkg::Profiles& profiles) {
  std::vector<std::string_view> candidates;
  candidates.push_back("debug");
  candidates.push_back("release");
  for (const pkg::ProfileTable& table : profiles.tables) {
    candidates.push_back(table.name);
  }
  return text::best_match(name, candidates);
}

}  // namespace

base::Result<pkg::Profiles, diag::Reported> load_profiles(
    PipelineContext& ctx,
    const path::Path& root) {
  PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(ctx.profiler, "profile", "frontend");
  // The profile file is small, so the probe, load, and parse are one
  // request, with the load the only file access of the three.
  base::Result<std::optional<source::FileId>, diag::Reported> found =
      load_config_file(ctx, root, pkg::PROFILE_FILE_NAME);
  if (found.is_err()) {
    return base::make_err(diag::Reported{});
  }
  std::optional<source::FileId> file = std::move(found).unwrap();
  if (!file.has_value()) {
    return base::make_ok(pkg::Profiles{});
  }
  const source::FileId loaded = *file;
  const path::Path path =
      root.join(pkg::CONFIG_DIR_NAME).join(pkg::PROFILE_FILE_NAME);
  ctx.plan_files.push_back(loaded);
  const std::optional<std::string_view> bytes = ctx.sources.bytes(loaded);
  if (!bytes.has_value()) {
    diag::DiagnosticBuilder builder =
        ctx.bag.build<i18n::Key::PkgProfileNotLoaded>(DiagCode::IoError,
                                                      path.as_view());
    builder.primary(diag::file_origin(loaded));
    (void)builder.emit();
    return base::make_err(diag::Reported{});
  }
  return pkg::parse_profile(*bytes, path.as_view(), loaded, ctx.bag, ctx.arena);
}

base::Result<BuildProfile, diag::Reported> resolve_profile(
    const ProfileRequest& request,
    const pkg::Profiles& profiles,
    diag::DiagBag& bag) {
  const std::string_view name =
      request.name.empty() ? DEFAULT_PROFILE_NAME : request.name;
  const pkg::ProfileTable* table = nullptr;
  for (const pkg::ProfileTable& candidate : profiles.tables) {
    if (candidate.name == name) {
      table = &candidate;
      break;
    }
  }
  if (table == nullptr && !is_builtin(name)) {
    diag::DiagnosticBuilder builder =
        bag.build<i18n::Key::PipelineUnknownProfile>(DiagCode::UnknownProfile,
                                                     name);
    if (request.name_origin.has_value()) {
      builder.primary(*request.name_origin);
    }
    // A profile is selected on the command line, so a quick-fix has no
    // file to rewrite; the closest name rides a note instead.
    if (const std::optional<std::string_view> candidate =
            closest_profile(name, profiles)) {
      builder.note<i18n::Key::PipelineDidYouMean>(*candidate);
    }
    (void)builder.emit();
    return base::make_err(diag::Reported{});
  }
  pkg::ProfileSettings settings = builtin_base(name);
  if (table != nullptr) {
    if (table->settings.optimize.has_value()) {
      settings.optimize = table->settings.optimize;
    }
    if (table->settings.on_panic.has_value()) {
      settings.on_panic = table->settings.on_panic;
    }
    if (table->settings.overflow_checks.has_value()) {
      settings.overflow_checks = table->settings.overflow_checks;
    }
  }
  if (request.on_panic.has_value()) {
    settings.on_panic = request.on_panic;
  }
  if (request.optimize.has_value()) {
    settings.optimize = request.optimize;
  }
  if (request.overflow_checks.has_value()) {
    settings.overflow_checks = request.overflow_checks;
  }
  const bool release = settings.optimize.value_or(name == "release");
  opt::OptimizationOptions optimizations = opt::default_options(release);

  if (table != nullptr) {
    for (const opt::OptOverride& override : table->settings.opt_overrides) {
      optimizations.features[static_cast<u32>(override.feature)] = override.on;
    }
  }
  for (const opt::OptOverride& override : request.opt_overrides) {
    optimizations.features[static_cast<u32>(override.feature)] = override.on;
  }
  optimizations.enabled = settings.optimize.value_or(false);
  return base::make_ok(
      BuildProfile{.optimize = settings.optimize.value_or(false),
                   .on_panic = settings.on_panic.value_or(pkg::OnPanic::Abort),
                   .overflow_checks = settings.overflow_checks.value_or(true),
                   .optimizations = optimizations});
}

}  // namespace pipeline
