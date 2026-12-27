// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "cli/clean_command.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cli/cli_config.h"
#include "cli/output.h"
#include "cli/result_code.h"
#include "diag/bag.h"
#include "fpag/base/result.h"
#include "pipeline/clean.h"
#include "pipeline/pipeline_context.h"

namespace cli {

ResultCode run_clean(const CliConfig& config,
                     pipeline::PipelineContext& ctx,
                     Envelope& envelope) {
  envelope.bag = &ctx.bag;
  envelope.sources = &ctx.sources;
  const std::string_view input = config.input.empty() ? "." : config.input;
  base::Result<pipeline::CleanResult, diag::Reported> cleaned =
      pipeline::clean_output(ctx, input, config.clean_cache_only,
                             config.target_list, config.clean_dry_run);
  if (cleaned.is_err() || ctx.bag.has_errors()) {
    envelope.status = Status::Error;
    return ResultCode::CleanFailed;
  }
  pipeline::CleanResult result = std::move(cleaned).unwrap();
  envelope.status = Status::Ok;
  envelope.outcome = Outcome::Cleaned;
  envelope.clean_dry_run = config.clean_dry_run;
  envelope.clean_paths.reserve(result.paths.size());
  for (pipeline::CleanPath& path : result.paths) {
    envelope.clean_paths.push_back(
        CleanedPath{std::move(path.path), path.bytes});
  }
  envelope.output_bytes = result.bytes;
  if (result.paths.size() == 1) {
    envelope.output_path = envelope.clean_paths.front().path;
  }
  return ResultCode::Success;
}

}  // namespace cli
