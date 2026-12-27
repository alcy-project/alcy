// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include "cli/cli_config.h"
#include "cli/output.h"
#include "cli/result_code.h"
#include "pipeline/pipeline_context.h"

namespace cli {

// `alcy clean`: removes the build output the named package or project
// wrote, so the next build starts cold.
ResultCode run_clean(const CliConfig& config,
                     pipeline::PipelineContext& ctx,
                     Envelope& envelope);

}  // namespace cli
