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
#include "opt/features.h"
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
// profile starts from the `debug` built-in's values: a custom profile
// never inherits the release profile's values, and says
// `opt-level = "o2"` itself when it wants them.
pkg::ProfileSettings builtin_base(std::string_view name) {
  if (name == "release") {
    return pkg::ProfileSettings{.opt_level = opt::OptLevel::O2,
                                .overflow_checks = false,
                                .debug_info = pkg::DebugInfoLevel::Off,
                                .asserts = false,
                                .backend = pkg::ProfileBackend::Llvm,
                                .opt_overrides = {}};
  }
  return pkg::ProfileSettings{.opt_level = opt::OptLevel::O0,
                              .overflow_checks = true,
                              .debug_info = pkg::DebugInfoLevel::Full,
                              .asserts = true,
                              .backend = pkg::ProfileBackend::Auto,
                              .opt_overrides = {}};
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
  bool debug_info_explicit = false;
  if (table != nullptr) {
    if (table->settings.opt_level.has_value()) {
      settings.opt_level = table->settings.opt_level;
    }
    if (table->settings.on_panic.has_value()) {
      settings.on_panic = table->settings.on_panic;
    }
    if (table->settings.overflow_checks.has_value()) {
      settings.overflow_checks = table->settings.overflow_checks;
    }
    if (table->settings.debug_info.has_value()) {
      settings.debug_info = table->settings.debug_info;
      debug_info_explicit = true;
    }
    if (table->settings.asserts.has_value()) {
      settings.asserts = table->settings.asserts;
    }
    if (table->settings.backend.has_value()) {
      settings.backend = table->settings.backend;
    }
  }
  if (request.on_panic.has_value()) {
    settings.on_panic = request.on_panic;
  }
  if (request.opt_level.has_value()) {
    settings.opt_level = request.opt_level;
  }
  if (request.debug_info.has_value()) {
    settings.debug_info = request.debug_info;
    debug_info_explicit = true;
  }
  if (request.overflow_checks.has_value()) {
    settings.overflow_checks = request.overflow_checks;
  }
  if (request.asserts.has_value()) {
    settings.asserts = request.asserts;
  }
  // The sanitizers ride the request alone: no table key carries them,
  // so the resolved value is the request's own.
  u8 sanitize = request.sanitize.value_or(pkg::SanitizerNone);
  const opt::OptLevel level = settings.opt_level.value_or(opt::OptLevel::O0);
  const bool optimized = level != opt::OptLevel::O0;
  opt::OptimizationOptions optimizations = opt::default_options(optimized);
  // Promotion rewrites a local's alloca away, and with it the place
  // its debug record names. A full-debug build keeps the slot unless
  // an override below asks for promotion back.
  if (settings.debug_info.value_or(pkg::DebugInfoLevel::Off) ==
      pkg::DebugInfoLevel::Full) {
    optimizations.features[static_cast<u32>(opt::Feature::Mem2Reg)] = false;
  }

  if (table != nullptr) {
    for (const opt::OptOverride& override : table->settings.opt_overrides) {
      optimizations.features[static_cast<u32>(override.feature)] = override.on;
    }
  }
  for (const opt::OptOverride& override : request.opt_overrides) {
    optimizations.features[static_cast<u32>(override.feature)] = override.on;
  }
  optimizations.enabled = optimized;
  return base::make_ok(BuildProfile{
      .opt_level = level,
      .debug_info = settings.debug_info.value_or(pkg::DebugInfoLevel::Off),
      .debug_info_explicit = debug_info_explicit,
      .on_panic = settings.on_panic.value_or(pkg::OnPanic::Abort),
      .overflow_checks = settings.overflow_checks.value_or(true),
      .asserts = settings.asserts.value_or(true),
      .backend = settings.backend.value_or(pkg::ProfileBackend::Auto),
      .sanitize = sanitize,
      .optimizations = optimizations});
}

}  // namespace pipeline
