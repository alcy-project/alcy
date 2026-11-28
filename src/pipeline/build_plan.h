// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <optional>
#include <string>

#include "path/path.h"
#include "pipeline/link_options.h"
#include "pipeline/profile.h"
#include "pipeline/profiler.h"

namespace pipeline {

// The settings one build runs with, resolved once at the command's entry
// and threaded as one value: the profile's switches and what a link would
// be handed. A stage reads the field it needs rather than taking the
// command line apart, and nothing re-derives a setting from another.
struct BuildPlan {
  BuildProfile profile;
  LinkOptions link;
  // Execution profile capture requested for a run. `off` leaves the
  // started program unwrapped; `out_dir` is empty only in that case.
  ProfilerKind profiler = ProfilerKind::Off;
  // An explicit bundle directory; absent asks the pipeline to place the
  // bundle under the artifact's build output directory instead.
  std::optional<path::Path> profile_out;
  // The timestamp is chosen once by the command, never read by a stage.
  std::string profile_stamp;
};

}  // namespace pipeline
