// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <string>
#include <vector>

#include "cli/cli_config.h"
#include "fpag/base/numeric.h"
#include "pipeline/pipeline_context.h"

namespace cli {

// One target configuration a command runs over: the resolved triple and
// its pointer width.
struct TargetSpec {
  std::string triple;
  u32 width = 64;
};

// The targets one invocation selects, in report order. An explicit
// `--target` list comes first, in the order given; `--all-targets` appends
// the targets the manifest declares (or the toolchain default set when it
// declares none), dropping duplicates. With neither, the host alone runs.
//
// A manifest that is missing, unreadable, or rejected contributes nothing:
// an explicit `--target` list still stands on its own, and with no explicit
// targets the configuration falls back to the host, so the run reports the
// failure through the ordinary diagnostic path.
std::vector<TargetSpec> resolve_invocation_targets(
    const CliConfig& config,
    pipeline::PipelineContext& context);

}  // namespace cli
