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
  // The optimization level the build asked for; `o0` runs no middle
  // end anywhere.
  opt::OptLevel opt_level = opt::OptLevel::O0;
  // How much debug information the emission carries.
  pkg::DebugInfoLevel debug_info = pkg::DebugInfoLevel::Off;
  // Whether the debug-info level came from a table key or an explicit
  // flag rather than a built-in default. A backend that cannot honor
  // an explicit level refuses the build; a default it cannot honor is
  // lowered to the closest level it carries.
  bool debug_info_explicit = false;
  pkg::OnPanic on_panic = pkg::OnPanic::Abort;
  // Whether the source arithmetic's checks are materialized; `debug` and
  // a profile the file defines say on, `release` says off.
  bool overflow_checks = true;
  // Whether `debug_assert` expands to a check; `debug` and a profile
  // the file defines say on, `release` says off.
  bool asserts = true;
  // What the profile asks of backend selection: `auto` chooses from the
  // target and output kind; a named family is a request that may fall back
  // with a warning when the request cannot be served.
  pkg::ProfileBackend backend = pkg::ProfileBackend::Auto;
  // The sanitizers this invocation asked for, as a pkg::Sanitizer
  // bitmask. A command-line selection only: no profile key carries it.
  u8 sanitize = pkg::SanitizerNone;
  // The resolved optimizer configuration; backends see this, not names.
  opt::OptimizationOptions optimizations{};

  // Whether any optimization runs at all: the level read as a switch,
  // for the gates that only care about that much.
  [[nodiscard]] bool optimize() const { return opt_level != opt::OptLevel::O0; }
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
  std::optional<opt::OptLevel> opt_level = std::nullopt;
  std::optional<pkg::DebugInfoLevel> debug_info = std::nullopt;
  std::optional<bool> overflow_checks = std::nullopt;
  std::optional<bool> asserts = std::nullopt;
  // The sanitizers the command line named, as a pkg::Sanitizer bitmask.
  std::optional<u8> sanitize = std::nullopt;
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
