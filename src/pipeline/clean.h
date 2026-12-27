// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "diag/bag.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "pipeline/pipeline_context.h"

namespace pipeline {

// One directory a clean removes, with the bytes it held before the
// removal. A dry run reports these and removes nothing.
struct CleanPath {
  // The directory, spelled the way the report names it.
  std::string path;
  u64 bytes = 0;
};

// What a clean did: the directories it removed (or would remove) and
// their total size.
struct CleanResult {
  std::vector<CleanPath> paths;
  u64 bytes = 0;
};

// Removes the build output the named directory's builds wrote. A
// package cleans its own `out/`; a project cleans the one `out/` its
// members share; a project member cleans its own `out/` and its
// directory under the project's, wherever a triple put one. The cache
// stays in `out/.cache` unless the whole `out/` goes with it: the
// entries are content-addressed, so a member's clean does not try to
// pick its own out of the project's shared directory.
//
// `cache_only` narrows the removal to the shared `out/.cache`.
// `targets`, when it names any, narrows it to those triples'
// directories. A dry run enumerates the same set and removes nothing.
base::Result<CleanResult, diag::Reported> clean_output(
    PipelineContext& ctx,
    std::string_view dir,
    bool cache_only,
    std::span<const std::string> targets,
    bool dry_run);

}  // namespace pipeline
