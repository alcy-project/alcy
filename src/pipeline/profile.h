// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <optional>
#include <span>
#include <string_view>

#include "diag/bag.h"
#include "diag/origin.h"
#include "fpag/base/result.h"
#include "opt/options.h"
#include "path/path.h"
#include "pipeline/pipeline_context.h"
#include "pkg/profile.h"

namespace pipeline {

// The profile a command starts from when nothing selects another.
constexpr std::string_view DEFAULT_PROFILE_NAME = "debug";

// The resolved settings one build runs with. Backends see these values,
// never a profile name.
struct BuildProfile {
  bool optimize = false;
  pkg::OnPanic on_panic = pkg::OnPanic::Abort;
  // Whether the source arithmetic's checks are materialized; `debug` and
  // a profile the file defines say on, `release` says off.
  bool overflow_checks = true;
  // The resolved optimizer configuration; backends see this, not names.
  opt::OptimizationOptions optimizations;
};

// What the command line selected: a profile name, and the keys an
// explicit flag overrides. An empty name selects the default; an unset
// override leaves the profile's value standing.
struct ProfileRequest {
  std::string_view name = DEFAULT_PROFILE_NAME;
  // Where the name was selected, when a command line carried it: the
  // origin an unknown profile points at.
  std::optional<diag::Origin> name_origin = std::nullopt;
  std::optional<pkg::OnPanic> on_panic = std::nullopt;
  std::optional<bool> optimize = std::nullopt;
  std::optional<bool> overflow_checks = std::nullopt;
  // Invocation-scoped overrides, applied after the profile's own table.
  std::span<const opt::OptOverride> opt_overrides;
};

// Loads `.alcy/profile.toml` beside `root`. An absent file is an empty
// set of tables, which is also what a command that reads no file
// passes.
base::Result<pkg::Profiles, diag::Reported> load_profiles(
    PipelineContext& ctx,
    const path::Path& root);

// Resolves `request` against the goal package's tables: the built-in
// profile's own values, the named table's keys over them, then the
// request's overrides. A name neither built in nor declared is a
// diagnostic.
base::Result<BuildProfile, diag::Reported> resolve_profile(
    const ProfileRequest& request,
    const pkg::Profiles& profiles,
    diag::DiagBag& bag);

}  // namespace pipeline
