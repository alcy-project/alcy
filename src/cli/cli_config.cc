// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "cli/cli_config.h"

#include <optional>
#include <span>
#include <string_view>

#include "codegen/backend.h"
#include "codegen/capability.h"
#include "i18n/messages.h"
#include "opt/options.h"
#include "pipeline/backend_emit.h"
#include "pipeline/diag_code.h"
#include "pipeline/emit_mode.h"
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
      .freestanding = config.freestanding || tool.freestanding,
      .sanitize = config.sanitize.value_or(pkg::SanitizerNone)};
}

void resolve_backend_options(const CliConfig& config,
                             pipeline::PipelineContext& ctx,
                             const pipeline::BuildProfile& profile) {
  ctx.backend_named = false;
  ctx.backend_fallback = false;
  // The Alcy IR modes are written by the pipeline itself; a backend flag
  // or profile key has nothing to do and stays unreported.
  if (config.emit == pipeline::EmitMode::Ir ||
      config.emit == pipeline::EmitMode::IrBinary) {
    ctx.backend = codegen::Backend::None;
    return;
  }
  // An explicit --backend is a request that must fail when the backend
  // cannot serve it, not one selection may replace.
  if (config.backend != codegen::Backend::None) {
    ctx.backend_named = true;
    ctx.backend = config.backend;
    return;
  }
  const codegen::OutputKind kind =
      pipeline::output_kind_for(config.emit, ctx.target);
  // A sanitized build whose checks need the runtime is an LLVM-backend
  // build: the instrumenting passes and the runtime the link adds
  // belong to it. The undefined checks ride either backend's passes and
  // trap without a runtime, so selection keeps its own answer there.
  if (((profile.sanitize & pkg::SanitizeAddress) != 0 || ctx.split_dwarf) &&
      profile.backend == pkg::ProfileBackend::Auto) {
    ctx.backend = codegen::Backend::Llvm;
    return;
  }
  if (profile.backend == pkg::ProfileBackend::Auto) {
    ctx.backend =
        pipeline::select_backend(ctx.target, kind, profile.optimize());
    return;
  }
  const codegen::Backend requested =
      profile.backend == pkg::ProfileBackend::Llvm ? codegen::Backend::Llvm
                                                   : codegen::Backend::Direct;
  if (pipeline::backend_supports(requested, kind, ctx.target)) {
    ctx.backend_named = true;
    ctx.backend = requested;
    return;
  }
  const std::optional<codegen::Backend> replacement =
      pipeline::fallback_backend(requested, ctx.target, kind,
                                 profile.optimize());
  if (!replacement.has_value()) {
    ctx.backend_named = true;
    ctx.backend = requested;
    return;
  }
  ctx.backend = *replacement;
  ctx.backend_fallback = true;
  const std::string_view requested_name = codegen::backend_name(requested);
  const std::string_view replacement_name = codegen::backend_name(*replacement);
  if (!codegen::is_available(requested, ctx.target)) {
    (void)ctx.bag.emit<i18n::Key::PipelineBackendFallbackNotBuilt>(
        pipeline::DiagCode::BackendFallback, requested_name, config.profile,
        ctx.target.triple, replacement_name);
    return;
  }
  (void)ctx.bag.emit<i18n::Key::PipelineBackendFallbackUnsupported>(
      pipeline::DiagCode::BackendFallback, requested_name, config.profile,
      pipeline::emit_mode_spelling(config.emit), ctx.target.triple,
      replacement_name);
}

}  // namespace cli
