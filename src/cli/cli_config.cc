// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "cli/cli_config.h"

#include <optional>
#include <span>
#include <string_view>

#include "codegen/backend.h"
#include "codegen/capability.h"
#include "opt/options.h"
#include "pipeline/backend_emit.h"
#include "pipeline/link_options.h"
#include "pipeline/pipeline_context.h"
#include "pipeline/profile.h"
#include "pkg/profile.h"
#include "pkg/toolchain.h"

namespace cli {

void apply_profile_facts(pipeline::PipelineContext& ctx,
                         const pipeline::BuildProfile& profile) {
  ctx.profile_facts = parser::ProfileFacts{
      .opt_level = opt::opt_level_name(profile.opt_level),
      .overflow_checks = profile.overflow_checks,
      .debug_info = pkg::debug_info_name(profile.debug_info),
      .on_panic = pkg::on_panic_name(profile.on_panic),
      .asserts = profile.asserts};
}

std::optional<opt::OptLevel> effective_opt_level(const CliConfig& config) {
  if (config.opt_level.has_value()) {
    return config.opt_level;
  }
  if (config.optimize.has_value()) {
    return *config.optimize ? opt::OptLevel::O2 : opt::OptLevel::O0;
  }
  return std::nullopt;
}

bool freestanding_elf_runnable(std::string_view triple) {
  if (triple.find("linux") == std::string_view::npos) {
    return false;
  }
  return triple.rfind("x86_64", 0) == 0 || triple.rfind("aarch64", 0) == 0 ||
         triple.rfind("arm64", 0) == 0 || triple.rfind("riscv64", 0) == 0;
}

pipeline::LinkOptions resolve_link_options(const CliConfig& config,
                                           const pkg::Toolchain& tool,
                                           std::string_view /*target*/) {
  // A flag replaces the file's list instead of adding to it, the same way
  // an explicit driver replaces the file's driver. A list half from each
  // could be predicted from neither.
  std::span<const std::string_view> args = tool.link_args;
  if (!config.link_args.empty()) {
    args = config.link_args;
  }
  return pipeline::LinkOptions{
      .driver = config.linker.empty() ? tool.linker : config.linker,
      .args = args,
      .freestanding = config.freestanding || tool.freestanding};
}

void resolve_backend_options(const CliConfig& config,
                             pipeline::PipelineContext& ctx,
                             const pipeline::BuildProfile& profile) {
  ctx.backend_named = config.backend != codegen::Backend::None;
  ctx.backend_fallback = false;
  // A named backend stands, even when the profile optimizes and that
  // backend cannot: the emitter's own refusal names the contradiction
  // better than a silent substitution would.
  if (ctx.backend_named) {
    ctx.backend = config.backend;
    return;
  }
  const codegen::OutputKind kind =
      pipeline::output_kind_for(config.emit, ctx.target);
  ctx.backend = pipeline::select_backend(ctx.target, kind, profile.optimize());
  ctx.backend_fallback =
      codegen::selection_fell_back(ctx.target, kind, profile.optimize());
}

}  // namespace cli
