// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <optional>
#include <string_view>

#include "diag/bag.h"
#include "fpag/base/result.h"
#include "path/path.h"
#include "pipeline/pipeline_context.h"
#include "source/source.h"

namespace pipeline {

// Finds a `.alcy/` config file from `root` upwards. The package's own
// file wins; an enclosing project root is the next stop. An absent file
// is a normal answer, and an unreadable one is reported through the bag.
base::Result<std::optional<source::FileId>, diag::Reported> load_config_file(
    PipelineContext& ctx,
    const path::Path& root,
    std::string_view name);

}  // namespace pipeline
