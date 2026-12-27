// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "cli/new_command.h"

#include <string>
#include <string_view>
#include <utility>

#include "cli/cli_config.h"
#include "cli/full_rules.h"
#include "cli/output.h"
#include "cli/result_code.h"
#include "pipeline/new.h"
#include "pipeline/pipeline_context.h"

namespace cli {

ResultCode run_new(const CliConfig& config,
                   pipeline::PipelineContext& ctx,
                   Envelope& envelope) {
  const std::string_view input = config.input.empty() ? "." : config.input;
  const bool creates_project = !config.project.empty();
  pipeline::NewResult result =
      creates_project
          ? pipeline::create_new_project(ctx, input, config.project, config.vcs,
                                         config.full, full_lint_rules())
          : pipeline::create_new_package(ctx, input, config.vcs, config.full,
                                         full_lint_rules());
  envelope.bag = &ctx.bag;
  envelope.sources = &ctx.sources;
  if (result.is_ok() && !ctx.bag.has_errors()) {
    const pipeline::TemplateResult created = std::move(result).unwrap();
    envelope.status = Status::Ok;
    envelope.outcome =
        creates_project ? Outcome::CreatedProject : Outcome::CreatedPackage;
    envelope.package_name = created.name;
    envelope.project_name = created.project;
    envelope.gitignore_appended =
        created.ignore_file == pipeline::IgnoreFile::Appended;
    envelope.gitignore_already_ignored =
        created.ignore_file == pipeline::IgnoreFile::AlreadyIgnored;
    envelope.kept_config_files = created.kept_config_files;
    envelope.package_dir = std::string(input);
    return ResultCode::Success;
  }
  envelope.status = Status::Error;
  return ResultCode::NewFailed;
}

}  // namespace cli
