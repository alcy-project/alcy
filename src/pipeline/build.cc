// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pipeline/build.h"

#include <algorithm>
#include <chrono>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "analyzer/resolve.h"
#include "base/hash.h"
#include "codegen/backend.h"
#include "codegen/capability.h"
#include "codegen/target.h"
#include "debug/fatal.h"
#include "diag/bag.h"
#include "diag/origin.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/debug/profiler/profile_scope.h"
#include "fpag/io/io_util.h"
#include "fpag/io/temp_dir.h"
#include "fpag/str/string_pool_id.h"
#include "i18n/messages.h"
#include "ir/common.h"
#include "ir/function.h"
#include "ir/serialize.h"
#include "ir/storage.h"
#include "ir/summary.h"
#include "ir/text_dump.h"
#include "ir/verifier.h"
#include "ir/write_input.h"
#include "lowering/lowering.h"
#include "opt/analyzer.h"
#include "opt/opt.h"
#include "overlay/overlay.h"
#include "path/path.h"
#include "pipeline/artifact.h"
#include "pipeline/backend_emit.h"
#include "pipeline/build_plan.h"
#include "pipeline/cache.h"
#include "pipeline/call_sites.h"
#include "pipeline/diag_code.h"
#include "pipeline/embedded_lld.h"
#include "pipeline/emit_mode.h"
#include "pipeline/frontend.h"
#include "pipeline/link_options.h"
#include "pipeline/pipeline_context.h"
#include "pipeline/profile.h"
#include "pipeline/spawn.h"
#include "pipeline/std_select.h"
#include "pkg/manifest.h"
#include "pkg/profile.h"
#include "source/source.h"
#include "symbol/mangle.h"
#include "target/target.h"

namespace pipeline {

namespace {

// The frontend and lowering without the release passes: the cache
// stores this form so the optimizer runs after a hit exactly as after
// a miss, and the entry check stays ahead of the lookup.
base::Result<lowering::LoweredPackage, diag::Reported> compile_tree_unoptimized(
    PipelineContext& ctx,
    analyzer::ModuleTree tree,
    bool needs_entry,
    std::string_view entry_name) {
  const bool has_main =
      !needs_entry || has_free_main(ctx, tree) || has_user_start(ctx, tree);
  base::Result<FrontendOutput, diag::Reported> out = run_frontend(ctx, tree);
  if (out.is_err() || ctx.bag.has_errors()) {
    return base::make_err(diag::Reported{});
  }
  if (!has_main) {
    const u32 index = ctx.bag.emit<i18n::Key::PipelineNoEntryPoint>(
        DiagCode::NoEntryPoint, entry_name);
    (void)index;
    return base::make_err(diag::Reported{});
  }
  FrontendOutput done = std::move(out).unwrap();
  return base::make_ok(std::move(done.package));
}

// The release passes run after borrow checking, so the ownership they
// leave behind still holds, and both backends - including the direct
// one with no middle end - see the same optimized IR.
base::Result<void, diag::Reported> optimize_package(
    PipelineContext& ctx,
    lowering::LoweredPackage& package,
    const BuildPlan& plan) {
  PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(ctx.profiler, "optimize-ir", "opt");
  base::Result<ir::VerifiedStorage, ir::VerificationError> optimized =
      opt::optimize(std::move(package.storage), ctx.target.width,
                    plan.profile.optimizations, ctx.profiler);
  if (optimized.is_err()) {
    const u32 index = ctx.bag.emit<i18n::Key::PipelineOptimizeFailed>(
        DiagCode::OptimizeFailed);
    (void)index;
    return base::make_err(diag::Reported{});
  }
  package.storage = std::move(optimized).unwrap();
  return base::make_ok();
}

}  // namespace

base::Result<lowering::LoweredPackage, diag::Reported> compile_tree(
    PipelineContext& ctx,
    analyzer::ModuleTree tree,
    const BuildPlan& plan,
    bool needs_entry,
    std::string_view entry_name) {
  base::Result<lowering::LoweredPackage, diag::Reported> package =
      compile_tree_unoptimized(ctx, tree, needs_entry, entry_name);
  if (package.is_err() || ctx.bag.has_errors()) {
    return base::make_err(diag::Reported{});
  }
  lowering::LoweredPackage lowered = std::move(package).unwrap();
  if ((plan.profile.optimize() &&
       optimize_package(ctx, lowered, plan).is_err()) ||
      ctx.bag.has_errors()) {
    return base::make_err(diag::Reported{});
  }
  return base::make_ok(std::move(lowered));
}

namespace {

// The artifact an unnamed target gets: its own name with the mode's
// suffix in place of its extension. A dot before the last separator is
// part of a directory name rather than an extension, and a mode with no
// suffix - the executable one on POSIX - has nothing to replace an
// extension with, so a target without one has to be named by the caller.
// The alternative, appending nothing, would write the artifact over the
// source at the same path.
base::Result<std::string, diag::Reported> default_output_path(
    PipelineContext& ctx,
    std::string_view target,
    EmitMode mode) {
  const usize separator = path::last_separator(target);
  const usize dot = target.rfind('.');
  const bool has_extension =
      dot != std::string_view::npos &&
      (separator == std::string_view::npos || dot > separator);
  std::string output(target);
  if (has_extension) {
    output.replace(dot, std::string::npos, suffix_for(ctx.target, mode));
    return base::make_ok(std::move(output));
  }
  std::string suffix = suffix_for(ctx.target, mode);
  if (suffix.empty()) {
    const u32 index = ctx.bag.emit<i18n::Key::PipelineCannotDeriveOutput>(
        DiagCode::NoOutputName, target);
    (void)index;
    return base::make_err(diag::Reported{});
  }
  return base::make_ok(std::move(output) + suffix);
}

}  // namespace

std::string suffix_for(const codegen::Target& target, EmitMode mode) {
  switch (mode) {
    case EmitMode::Object: return ".o";
    case EmitMode::Asm: return ".s";
    case EmitMode::LlvmIr: return ".ll";
    case EmitMode::LlvmBitcode: return ".bc";
    case EmitMode::Ir: return ".ir";
    case EmitMode::IrBinary: return ".irb";
    case EmitMode::Executable: break;
  }
  // A wasm executable is the final module itself; every other target's
  // executable suffix is the platform's.
  return target.is_wasm() ? std::string(".wasm")
                          : std::string(path::executable_suffix());
}

// Appends the advice a backend refusal carries to the refusal itself:
// the OS mismatch as a note, the candidate list as the help that names
// what would work. Child notes of one diagnostic keep the refusal and
// its fix together, where separate diagnostics let the advice scroll
// away from the line it explains.
void attach_backend_suggestions(diag::DiagnosticBuilder& builder,
                                PipelineContext& ctx,
                                codegen::OutputKind kind,
                                codegen::UnsupportedReason reason,
                                bool optimize);

base::Result<void, diag::Reported> report_emit_failure(
    PipelineContext& ctx,
    codegen::EmitError error,
    codegen::OutputKind kind,
    const std::string& output_path,
    bool optimize) {
  // A backend that already reported the construct it could not encode has
  // said what went wrong; a second line saying the output could not be
  // written only buries the span.
  if (ctx.bag.has_errors()) {
    return base::make_err(diag::Reported{});
  }
  switch (error) {
    case codegen::EmitError::UnknownTarget: {
      diag::DiagnosticBuilder builder =
          ctx.bag.build<i18n::Key::PipelineUnknownTarget>(
              DiagCode::UnknownTarget, ctx.target.triple);
      attach_backend_suggestions(builder, ctx, kind,
                                 codegen::UnsupportedReason::UnknownName,
                                 optimize);
      (void)builder.emit();
      break;
    }
    case codegen::EmitError::CannotOptimize: {
      const u32 index =
          ctx.bag.emit<i18n::Key::PipelineCannotOptimize>(DiagCode::IoError);
      (void)index;
      break;
    }
    case codegen::EmitError::NoOptimizer: {
      const u32 index = ctx.bag.emit<i18n::Key::PipelineBackendNoOptimizer>(
          DiagCode::NoOptimizer, codegen::backend_name(ctx.backend));
      (void)index;
      break;
    }
    case codegen::EmitError::Unsupported: {
      diag::DiagnosticBuilder builder =
          ctx.bag.build<i18n::Key::PipelineBackendUnsupported>(
              DiagCode::UnsupportedOutput, codegen::backend_name(ctx.backend));
      attach_backend_suggestions(
          builder, ctx, kind, codegen::UnsupportedReason::Incapable, optimize);
      (void)builder.emit();
      break;
    }
    case codegen::EmitError::CannotEmit: {
      if (kind == codegen::OutputKind::Module) {
        const u32 index = ctx.bag.emit<i18n::Key::PipelineCannotEmitModule>(
            DiagCode::CannotEmitModule, output_path);
        (void)index;
      } else {
        const u32 index = ctx.bag.emit<i18n::Key::PipelineCannotEmitObject>(
            DiagCode::IoError, output_path);
        (void)index;
      }
      break;
    }
  }
  return base::make_err(diag::Reported{});
}

// Writes bytes to `output_path`, whose parent directory is the caller's
// to have made: every mode writes to one path, and the path is chosen
// before the mode is acted on.
base::Result<void, diag::Reported> write_output(PipelineContext& ctx,
                                                std::string_view what,
                                                const std::string& output_path,
                                                std::span<const u8> bytes) {
  if (!io::write_file(bytes, output_path)) {
    diag::DiagnosticBuilder builder =
        ctx.bag.build<i18n::Key::PipelineCannotWrite>(DiagCode::IoError, what,
                                                      output_path);
    builder.primary(
        diag::path_origin(output_path, diag::PathOperation::Write,
                          diag::IoError{.kind = diag::IoErrorKind::WriteFailed,
                                        .system_code = 0,
                                        .system_message = {},
                                        .has_system_code = false}));
    (void)builder.emit();
    return base::make_err(diag::Reported{});
  }
  return base::make_ok();
}

// The selection a refusal answers to, as the origin a reader resolves
// against the report's configuration view: automatic selection or a
// profile fallback is the configuration's choice, so it names itself. A
// backend named explicitly by the command line or profile is the user's
// own spelling, so the refusal carries no configuration claim rather than
// dressing it up as a default.
void attach_backend_origin(diag::DiagnosticBuilder& builder,
                           PipelineContext& ctx) {
  if (ctx.backend_named) {
    return;
  }
  builder.primary(diag::configuration_origin(
      diag::ConfigurationField::Backend, ctx.backend_fallback
                                             ? diag::SelectionReason::Fallback
                                             : diag::SelectionReason::Default));
}

// Names the backends this binary can use for this request. The candidates
// come from the same table selection uses, so a refusal and a default
// cannot disagree about what is available.
void attach_backend_suggestions(diag::DiagnosticBuilder& builder,
                                PipelineContext& ctx,
                                codegen::OutputKind kind,
                                codegen::UnsupportedReason reason,
                                bool optimize) {
  const codegen::CapabilityAdvice advice =
      codegen::suggestions(reason, ctx.target, kind, optimize);
  if (advice.os_mismatch) {
    builder.note<i18n::Key::PipelineBackendOsMismatch>();
  }
  std::string text;
  for (const codegen::Backend backend : advice.candidates) {
    if (!text.empty()) {
      text += ", ";
    }
    text += codegen::backend_name(backend);
    text += " for ";
    text += ctx.target.triple;
  }
  if (text.empty()) {
    text = "none";
  }
  builder.help<i18n::Key::PipelineBackendSuggestions>(text);
}

// The most debug information the chosen backend, target and output
// kind can carry. Both backend families carry `full` for native
// objects; wasm carries the module's `name` section, which a `line`
// request lowers to.
pkg::DebugInfoLevel supported_debug_info(PipelineContext& ctx,
                                         codegen::OutputKind kind) {
  if (ctx.target.is_wasm()) {
    return pkg::DebugInfoLevel::Line;
  }
  if (ctx.backend == codegen::Backend::Llvm) {
    return pkg::DebugInfoLevel::Full;
  }
  if (ctx.backend == codegen::Backend::Direct &&
      kind == codegen::OutputKind::Object) {
    if (ctx.target.triple.rfind("x86_64", 0) == 0) {
      return pkg::DebugInfoLevel::Full;
    }
    if (ctx.target.triple.rfind("aarch64", 0) == 0 ||
        ctx.target.triple.rfind("riscv64", 0) == 0) {
      return pkg::DebugInfoLevel::Full;
    }
  }
  return pkg::DebugInfoLevel::Off;
}

// The level an emission actually carries: the requested level lowered
// to what the chosen backend, target and kind support.
pkg::DebugInfoLevel effective_debug_info(PipelineContext& ctx,
                                         codegen::OutputKind kind,
                                         const BuildProfile& profile) {
  const pkg::DebugInfoLevel supported = supported_debug_info(ctx, kind);
  return profile.debug_info <= supported ? profile.debug_info : supported;
}

// Refuses an emission the context cannot answer: no backend, a backend
// this build does not carry, a kind the backend does not support, a
// debug-info level the backend cannot carry when one was asked for
// explicitly, and a freestanding executable on a target with no exit
// sequence. Every object path runs it, single-part or split, so a
// refusal names the reason rather than reaching an emitter that would
// guess.
base::Result<void, diag::Reported> check_emission(PipelineContext& ctx,
                                                  codegen::OutputKind kind,
                                                  bool is_lib,
                                                  const BuildProfile& profile) {
  const bool optimize = profile.optimize();
  if (ctx.backend == codegen::Backend::None) {
    const u32 index =
        ctx.bag.emit<i18n::Key::PipelineNoBackend>(DiagCode::NoBackend);
    (void)index;
    return base::make_err(diag::Reported{});
  }
  if (!codegen::is_available(ctx.backend, ctx.target)) {
    diag::DiagnosticBuilder builder =
        ctx.bag.build<i18n::Key::PipelineBackendNotBuilt>(
            DiagCode::NoBackend, codegen::backend_name(ctx.backend));
    attach_backend_origin(builder, ctx);
    attach_backend_suggestions(builder, ctx, kind,
                               codegen::UnsupportedReason::NotBuilt, optimize);
    (void)builder.emit();
    return base::make_err(diag::Reported{});
  }
  if (kind == codegen::OutputKind::Assembly && ctx.target.is_wasm()) {
    const u32 index = ctx.bag.emit<i18n::Key::PipelineWasmHasNoAssembly>(
        DiagCode::UnsupportedOutput);
    (void)index;
    return base::make_err(diag::Reported{});
  }
  if (!backend_supports(ctx.backend, kind, ctx.target)) {
    diag::DiagnosticBuilder builder =
        ctx.bag.build<i18n::Key::PipelineBackendUnsupported>(
            DiagCode::UnsupportedOutput, codegen::backend_name(ctx.backend));
    attach_backend_origin(builder, ctx);
    attach_backend_suggestions(builder, ctx, kind,
                               codegen::UnsupportedReason::Incapable, optimize);
    (void)builder.emit();
    return base::make_err(diag::Reported{});
  }
  {
    const pkg::DebugInfoLevel supported = supported_debug_info(ctx, kind);
    if (profile.debug_info > supported) {
      if (profile.debug_info_explicit) {
        const u32 index = ctx.bag.emit<i18n::Key::PipelineDebugInfoUnsupported>(
            DiagCode::DebugInfoUnsupported, codegen::backend_name(ctx.backend),
            pkg::debug_info_name(profile.debug_info));
        (void)index;
        return base::make_err(diag::Reported{});
      }
      const u32 index = ctx.bag.emit<i18n::Key::PipelineDebugInfoLowered>(
          DiagCode::DebugInfoUnsupported,
          pkg::debug_info_name(profile.debug_info),
          pkg::debug_info_name(supported), codegen::backend_name(ctx.backend));
      (void)index;
    }
  }
  if (ctx.split_dwarf && (ctx.backend != codegen::Backend::Llvm ||
                          ctx.target.is_wasm() || ctx.target.is_apple() ||
                          profile.debug_info != pkg::DebugInfoLevel::Full)) {
    const u32 index = ctx.bag.emit<i18n::Key::PipelineSplitDwarfUnsupported>(
        DiagCode::UnsupportedOutput);
    (void)index;
    return base::make_err(diag::Reported{});
  }
  if (profile.sanitize != pkg::SanitizerNone) {
    // The undefined checks ride the instrumenting passes alone: either
    // native backend carries them, and they trap without a runtime.
    // The address checks need the LLVM passes and the runtime their
    // link pulls in, so a native llvm emission with a hosted link is
    // the only shape that carries them.
    const bool wants_address = (profile.sanitize & pkg::SanitizeAddress) != 0;
    const bool native = !ctx.target.is_wasm();
    if (!native) {
      const u32 index = ctx.bag.emit<i18n::Key::PipelineSanitizeUnsupported>(
          DiagCode::UnsupportedOutput, codegen::backend_name(ctx.backend));
      (void)index;
      return base::make_err(diag::Reported{});
    }
    if (wants_address && ctx.backend != codegen::Backend::Llvm) {
      const u32 index = ctx.bag.emit<i18n::Key::PipelineSanitizeUnsupported>(
          DiagCode::UnsupportedOutput, codegen::backend_name(ctx.backend));
      (void)index;
      return base::make_err(diag::Reported{});
    }
    if (wants_address && ctx.freestanding) {
      const u32 index = ctx.bag.emit<i18n::Key::PipelineSanitizeFreestanding>(
          DiagCode::UnsupportedOutput);
      (void)index;
      return base::make_err(diag::Reported{});
    }
  }
  if (ctx.freestanding && !is_lib) {
    // The exit sequence is written per architecture, so a target with
    // no sequence has no freestanding entry to emit. A Darwin target
    // has no sequence at all: its kernel is not the runtime's route,
    // and libSystem is the only sanctioned one, so freestanding is
    // refused there. Refusing here names the target instead of leaving
    // the emitter to guess.
    const std::string_view triple = ctx.target.triple;
    const std::string_view arch = triple.substr(0, triple.find('-'));
    const bool apple = triple.find("apple") != std::string_view::npos ||
                       triple.find("darwin") != std::string_view::npos ||
                       triple.find("macos") != std::string_view::npos;
    if (apple) {
      const u32 index =
          ctx.bag.emit<i18n::Key::PipelineFreestandingAppleTarget>(
              DiagCode::UnsupportedOutput, ctx.target.triple);
      (void)index;
      return base::make_err(diag::Reported{});
    }
    if (arch != "x86_64" && arch != "aarch64" && arch != "riscv64") {
      const u32 index = ctx.bag.emit<i18n::Key::PipelineFreestandingTarget>(
          DiagCode::UnsupportedOutput, ctx.target.triple);
      (void)index;
      return base::make_err(diag::Reported{});
    }
  }
  return base::make_ok();
}

// One emission's inputs, owned as one object: the rendered call sites and
// the arithmetic overlay live here so the request can borrow them, and the
// request itself is assembled once rather than per emission path. Built in
// place, because the request points into its own members.
struct Emission {
  std::vector<str::StringPoolId> site_names;
  overlay::Overlay checks;
  std::optional<opt::OptimizationTable> facts;
  std::optional<DebugLocations> debug_locations;
  // The split-DWARF side file's bytes and the name the skeleton CU
  // writes into DW_AT_dwo_name, matching the file beside the artifact.
  std::vector<u8> dwo;
  std::string dwo_name;
  // A library's surface functions, by index: what a dependent links by.
  std::vector<ir::FunctionIdx> exported_functions;
  std::optional<codegen::EmitRequest> request;

  Emission(PipelineContext& ctx,
           lowering::LoweredPackage& package,
           BuildProfile profile,
           codegen::OutputKind kind,
           bool is_lib,
           u32 parts,
           u32 workers,
           std::string_view dwo_name = {}) {
    this->dwo_name = std::string(dwo_name);
    // The rendered sites serve both the checks' aborts and a backtrace's
    // call sites; one rendering fills both.
    if (profile.overflow_checks ||
        profile.on_panic == pkg::OnPanic::Backtrace) {
      site_names = render_instr_sites(ctx, package.instr_spans);
    }
    const pkg::DebugInfoLevel debug_level =
        effective_debug_info(ctx, kind, profile);
    if (debug_level != pkg::DebugInfoLevel::Off) {
      debug_locations = render_debug_locations(ctx, package);
    }
    // The build's checks ride beside the IR: one walk turns the
    // profile into per-instruction entries the backend realizes. A build
    // with the checks off computes nothing.
    if (profile.overflow_checks ||
        (profile.sanitize & pkg::SanitizeUndefined) != 0) {
      checks = overlay::build(*package.storage, profile.overflow_checks,
                              (profile.sanitize & pkg::SanitizeUndefined) != 0,
                              site_names);
    }
    if (profile.optimize()) {
      PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(ctx.profiler, "analyze", "opt");
      facts =
          opt::analyze(*package.storage, profile.optimizations, ctx.profiler);
    }
    // A summary row with code is what a dependent links by name
    // ; a parametric body is cloned from the summary instead
    //. Everything else in a library object stays this
    // object's own code.
    for (const ir::SummaryEntry& row : package.summary) {
      if (row.function.is_valid() &&
          !package.storage->is_parametric(row.function)) {
        exported_functions.push_back(row.function);
      }
    }
    // A library's request names its surface, even when the surface is
    // empty; a request that names none (a binary's object, a relocatable
    // module) keeps every symbol.
    const std::optional<std::span<const ir::FunctionIdx>> surface =
        is_lib ? std::optional<std::span<const ir::FunctionIdx>>(
                     exported_functions)
               : std::nullopt;
    request = codegen::EmitRequest{
        .storage = std::move(package.storage),
        .instr_spans = package.instr_spans,
        .instr_site_names = profile.on_panic == pkg::OnPanic::Backtrace
                                ? std::span<const str::StringPoolId>(site_names)
                                : std::span<const str::StringPoolId>{},
        .strings = &ctx.strings,
        .bag = &ctx.bag,
        .target = ctx.target,
        .emit_entry = !is_lib,
        .exported_functions = surface,
        .module_name = ctx.module_name,
        .overlay =
            checks.entries.empty()
                ? nullptr
                : (profile.overflow_checks ||
                           (profile.sanitize & pkg::SanitizeUndefined) != 0
                       ? &checks
                       : nullptr),
        .facts = profile.optimize() ? &*facts : nullptr,
        .kind = kind,
        .options =
            codegen::EmitOptions{
                .freestanding = ctx.freestanding,
                .asm_syntax = ctx.asm_syntax,
                .backtrace = profile.on_panic == pkg::OnPanic::Backtrace,
                .opt_level = profile.opt_level,
                .debug_info = debug_level,
                .sanitize = profile.sanitize,
                .optimizations = profile.optimizations,
                .parts = parts,
                .workers = workers,
                .profiler = ctx.profiler,
                .split_dwarf = ctx.split_dwarf,
                .dwo_name = this->dwo_name,
            },
        .debug_files = debug_locations ? std::span<const str::StringPoolId>(
                                             debug_locations->files)
                                       : std::span<const str::StringPoolId>{},
        .instr_locations = debug_locations
                               ? std::span<const codegen::SourceLocation>(
                                     debug_locations->instr)
                               : std::span<const codegen::SourceLocation>{},
        .func_locations = debug_locations
                              ? std::span<const codegen::SourceLocation>(
                                    debug_locations->funcs)
                              : std::span<const codegen::SourceLocation>{},
        .debug_variables =
            debug_locations
                ? std::span<const codegen::DebugVariable>(debug_locations->vars)
                : std::span<const codegen::DebugVariable>{},
        .debug_scopes =
            debug_locations
                ? std::span<const codegen::DebugScope>(debug_locations->scopes)
                : std::span<const codegen::DebugScope>{},
        .instr_scopes = debug_locations ? std::span<const u32>(
                                              debug_locations->instr_scopes)
                                        : std::span<const u32>{},
        .struct_field_names =
            debug_locations
                ? std::span<const std::span<const str::StringPoolId>>(
                      debug_locations->struct_field_spans)
                : std::span<const std::span<const str::StringPoolId>>{},
        .dwo_bytes = ctx.split_dwarf ? &dwo : nullptr,
    };
  }

  // The request, moved out. The tables above must outlive it, so the
  // emission is consumed where it was built; the constructor is what
  // makes it engaged.
  codegen::EmitRequest take_request() {
    if (!request.has_value()) {
      UNREACHABLE();
    }
    return std::move(*request);
  }
};

// The profiler's name for one output kind, so each emission path shows up
// as its own stage.
std::string_view emission_scope(codegen::OutputKind kind) {
  switch (kind) {
    case codegen::OutputKind::Object: return "emit-object";
    case codegen::OutputKind::Assembly: return "emit-asm";
    case codegen::OutputKind::Text: return "emit-ir";
    case codegen::OutputKind::Bitcode: return "emit-bitcode";
    case codegen::OutputKind::Module: return "emit-wasm";
  }
  return "emit";
}

// The `.dwo` name a split-DWARF build writes beside its artifact.
std::string dwo_name_of(std::string_view output_path) {
  const usize slash = output_path.rfind('/');
  const std::string_view name = slash == std::string_view::npos
                                    ? output_path
                                    : output_path.substr(slash + 1);
  return std::string(name) + ".dwo";
}

// Emits one lowered package through the backend the context names. The
// kind is what the backend is asked for; `what` is the noun a write
// failure uses ("object", "ir", "wasm module").
base::Result<void, diag::Reported> emit_package_output(
    PipelineContext& ctx,
    lowering::LoweredPackage& package,
    BuildProfile profile,
    const std::string& output_path,
    bool is_lib,
    codegen::OutputKind kind,
    std::string_view what) {
  PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(ctx.profiler, emission_scope(kind),
                                           "backend");
  if (check_emission(ctx, kind, is_lib, profile).is_err()) {
    return base::make_err(diag::Reported{});
  }
  Emission emission(ctx, package, profile, kind, is_lib, /*parts=*/1,
                    /*workers=*/1, dwo_name_of(output_path));
  base::Result<std::vector<u8>, codegen::EmitError> bytes =
      emit_with_backend(ctx.backend, emission.take_request());
  if (bytes.is_err()) {
    return report_emit_failure(ctx, std::move(bytes).unwrap_err(), kind,
                               output_path, profile.optimize());
  }
  base::Result<void, diag::Reported> written =
      write_output(ctx, what, output_path, std::move(bytes).unwrap());
  if (written.is_err()) {
    return base::make_err(diag::Reported{});
  }
  if (!emission.dwo.empty()) {
    if (write_output(ctx, "split debug info", output_path + ".dwo",
                     emission.dwo)
            .is_err()) {
      return base::make_err(diag::Reported{});
    }
  }
  return base::make_ok();
}

u32 codegen_parts(const lowering::LoweredPackage& package,
                  bool optimize,
                  u32 workers,
                  u8 sanitize,
                  bool split_dwarf) {
  constexpr u32 FUNCTIONS_PER_PART = 128;
  constexpr u32 MAX_PARTS = 16;
  // A sanitized build stays whole: the metadata the instrumenting pass
  // attaches does not survive the partition clone, and the thin link's
  // summary build trips over the module constructor the pass adds.
  // Sanitized builds are a debugging tool; the instrumentation is the
  // cost that matters.
  // A split-DWARF build writes one object and one `.dwo` beside it,
  // named by a single skeleton CU.
  if (sanitize != pkg::SanitizerNone || split_dwarf) {
    return 1;
  }
  const u32 functions = static_cast<u32>(package.storage->functions().size());
  const u32 by_size = std::clamp(functions / FUNCTIONS_PER_PART, 1u, MAX_PARTS);
  if (optimize) {
    return by_size;
  }
  // Without a middle end the parts only spread code generation. Four
  // bodies per part keeps the split's bitcode round trip behind the
  // parallelism it buys, and the workers bound what extra parts could
  // serve: beyond them the round trips multiply and nothing runs on
  // the parts they add.
  const u32 by_workers = std::min(workers, functions / 4);
  return std::clamp(std::max(by_size, by_workers), 1u, MAX_PARTS);
}

base::Result<std::vector<std::string>, diag::Reported> emit_package_objects(
    PipelineContext& ctx,
    lowering::LoweredPackage& package,
    const BuildPlan& plan,
    const io::TempDir& scratch,
    bool is_lib,
    u32 parts,
    std::string_view dwo_name = {}) {
  PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(ctx.profiler, "emit-object",
                                           "backend");
  if (check_emission(ctx, codegen::OutputKind::Object, is_lib, plan.profile)
          .is_err()) {
    return base::make_err(diag::Reported{});
  }
  // The split emission carries the same tables as the whole one.
  Emission emission(ctx, package, plan.profile, codegen::OutputKind::Object,
                    is_lib, parts, ctx.requested_jobs(), dwo_name);
  base::Result<std::vector<std::vector<u8>>, codegen::EmitError> emitted =
      emit_artifacts_with_backend(ctx.backend, emission.take_request());
  if (emitted.is_err()) {
    (void)report_emit_failure(ctx, std::move(emitted).unwrap_err(),
                              codegen::OutputKind::Object, "object",
                              plan.profile.optimize());
    return base::make_err(diag::Reported{});
  }
  std::vector<std::vector<u8>> objects = std::move(emitted).unwrap();
  std::vector<std::string> paths;
  paths.reserve(objects.size());
  for (usize at = 0; at < objects.size(); ++at) {
    const std::string name =
        at == 0 ? std::string("main.o") : "main." + std::to_string(at) + ".o";
    const std::string path = scratch.join(name);
    if (write_output(ctx, "object", path, objects[at]).is_err()) {
      return base::make_err(diag::Reported{});
    }
    if (at == 0 && !emission.dwo.empty()) {
      // The skeleton CU names the same file the final artifact carries.
      const std::string dwo_path = emission.dwo_name.empty()
                                       ? path + ".dwo"
                                       : scratch.join(emission.dwo_name);
      if (write_output(ctx, "split debug info", dwo_path, emission.dwo)
              .is_err()) {
        return base::make_err(diag::Reported{});
      }
    }
    paths.push_back(path);
  }
  return base::make_ok(std::move(paths));
}

struct IrWriteInput {
  SourceFiles files;
  std::vector<ir::AddrName> addr_names;
  std::vector<ir::DebugVarRow> debug_vars;
  std::vector<ir::DebugScopeRow> debug_scopes;
  std::vector<std::span<const std::string_view>> struct_field_spans;
  ir::WriteInput input;

  IrWriteInput(PipelineContext& ctx,
               lowering::LoweredPackage& package,
               std::span<const ir::SummaryEntry> summary,
               std::span<const source::FileId> closure_ids)
      : files(source_file_table(ctx, closure_ids)) {
    addr_names.reserve(package.addr_names.size());
    for (const lowering::LoweredPackage::AddrInfo& entry : package.addr_names) {
      addr_names.push_back(ir::AddrName{entry.addr, entry.name, entry.is_param,
                                        entry.is_capture});
    }
    debug_vars.reserve(package.debug_vars.size());
    for (const lowering::LoweredPackage::DebugVar& var : package.debug_vars) {
      debug_vars.emplace_back(var.addr, var.type, var.name, var.decl,
                              var.is_param, var.scope);
    }
    debug_scopes.reserve(package.debug_scopes.size());
    for (const lowering::LoweredPackage::DebugScope& scope :
         package.debug_scopes) {
      debug_scopes.push_back(ir::DebugScopeRow{
          .function = scope.function.is_valid() ? scope.function.idx : U32_MAX,
          .parent = scope.parent,
          .span = scope.span,
          .line = scope.line,
          .column = scope.column,
      });
    }
    struct_field_spans.reserve(package.struct_field_names.size());
    for (const std::vector<std::string_view>& names :
         package.struct_field_names) {
      struct_field_spans.emplace_back(names);
    }
    input = ir::WriteInput{
        .storage = &*package.storage,
        .strings = &ctx.strings,
        .instr_spans = package.instr_spans,
        .files = ir::FileTable{.names = files.names, .hashes = files.hashes},
        .addr_names = addr_names,
        .func_spans = package.func_spans,
        .debug_vars = debug_vars,
        .debug_scopes = debug_scopes,
        .struct_field_names = struct_field_spans,
        .summary = summary,
        .needs_drop = package.needs_drop,
        .not_movable = package.not_movable,
        .prelude_functions = package.prelude_functions,
        .width = ctx.target.width,
        .compiler_version = ctx.version,
    };
  }
};

// The symbol one summary row's code is written under: the same encoding
// the emitter gives the function, so a dependent links by it.
std::string linkable_symbol(PipelineContext& ctx,
                            lowering::LoweredPackage& package,
                            const ir::SummaryEntry& row) {
  const ir::FunctionMeta& meta =
      package.storage->functions()[row.function].meta;
  if (meta.kind == ir::SymbolKind::Foreign || meta.c_export) {
    return std::string(ctx.strings.get(meta.name));
  }
  symbol::Signature signature;
  signature.path = std::string(ctx.strings.get(meta.path));
  signature.name = std::string(ctx.strings.get(meta.name));
  signature.owner = meta.owner;
  switch (meta.kind) {
    case ir::SymbolKind::Free:
      signature.kind = symbol::Signature::Kind::Free;
      break;
    case ir::SymbolKind::Assoc:
      signature.kind = symbol::Signature::Kind::Assoc;
      break;
    case ir::SymbolKind::Method:
      signature.kind = symbol::Signature::Kind::Method;
      break;
    case ir::SymbolKind::Foreign: break;
  }
  // Every row with code is concrete, so it carries no instantiation
  // arguments to encode.
  return symbol::mangle(signature, *package.storage, ctx.strings);
}

// The binary form of a lowered package, for the cache to store and for
// `--emit=ir-bc` to write: one serialization serves both.
std::vector<u8> serialize_package_ir(
    PipelineContext& ctx,
    lowering::LoweredPackage& package,
    bool is_lib,
    std::span<const source::FileId> closure_ids) {
  // A dependent resolves against a library's summary; a bin's artifact
  // carries none.
  const std::span<const ir::SummaryEntry> summary =
      is_lib ? std::span<const ir::SummaryEntry>(package.summary)
             : std::span<const ir::SummaryEntry>();
  // Each row with code names the symbol a dependent links against.
  std::vector<ir::SummaryEntry> rows(summary.begin(), summary.end());
  std::vector<ir::FunctionIdx> parametric(
      package.storage->parametric_functions().begin(),
      package.storage->parametric_functions().end());
  std::sort(parametric.begin(), parametric.end());
  for (ir::SummaryEntry& row : rows) {
    if (!row.function.is_valid()) {
      continue;
    }
    // A parametric body has no ABI to link by; a dependent clones it
    // from the carried storage instead.
    if (std::binary_search(parametric.begin(), parametric.end(),
                           row.function)) {
      continue;
    }
    const std::string symbol = linkable_symbol(ctx, package, row);
    const std::optional<str::StringPoolId> id =
        ctx.strings.intern_copied(symbol);
    if (id.has_value()) {
      row.symbol = *id;
    }
  }
  IrWriteInput write_input(ctx, package, rows, closure_ids);
  return ir::serialize(write_input.input);
}

// The Alcy IR text view. It runs before the backend is consulted, because
// the form belongs to the pipeline: a build with no code generator still
// writes it.
base::Result<void, diag::Reported> emit_package_ir_text(
    PipelineContext& ctx,
    lowering::LoweredPackage& package,
    BuildProfile profile,
    const std::string& output_path,
    std::span<const source::FileId> closure_ids) {
  PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(ctx.profiler, "dump-ir", "backend");
  (void)profile;
  IrWriteInput write_input(ctx, package, /*summary=*/{}, closure_ids);
  const std::string text = ir::write_text(write_input.input);
  const std::span<const u8> bytes(reinterpret_cast<const u8*>(text.data()),
                                  text.size());
  return write_output(ctx, "ir", output_path, bytes);
}

// The binary form of the same package, for a reader rather than an eye.
base::Result<void, diag::Reported> emit_package_ir_binary(
    PipelineContext& ctx,
    lowering::LoweredPackage& package,
    BuildProfile profile,
    const std::string& output_path,
    bool is_lib,
    std::span<const source::FileId> closure_ids) {
  PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(ctx.profiler, "emit-ir-bc",
                                           "backend");
  (void)profile;
  const std::vector<u8> bytes =
      serialize_package_ir(ctx, package, is_lib, closure_ids);
  return write_output(ctx, "ir binary", output_path, bytes);
}

base::Result<void, diag::Reported> link_executable(
    PipelineContext& ctx,
    LinkOptions link,
    std::span<const std::string> object_paths,
    const std::string& exe_path) {
  PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(ctx.profiler, "link", "backend");
  ctx.link_sdk_path.clear();
  // A configured linker replaces the embedded one; the embedded one runs
  // in-process where the build has it and the platform's link inputs are
  // found. The probe is one-time and reads the install's files, so it
  // gets its own row in a time trace.
  // The embedded linker links what the host can run, and nothing else:
  // another target's objects belong to a driver that knows how to name
  // them and the libraries around them.
  const bool cross_target = ctx.target.triple != codegen::host_triple();
  if (link.driver.empty() && cross_target) {
    const u32 index = ctx.bag.emit<i18n::Key::PipelineCrossLinkDriverMissing>(
        DiagCode::LinkError, ctx.target.triple);
    (void)index;
    return base::make_err(diag::Reported{});
  }
  if (link.driver.empty()) {
    // The embedded link names its inputs itself: crt and libc, no
    // sanitizer runtime. The undefined checks trap without one; the
    // address checks need the driver's spelling of it.
    if ((link.sanitize & pkg::SanitizeAddress) != 0) {
      const u32 index = ctx.bag.emit<i18n::Key::PipelineSanitizeNeedsDriver>(
          DiagCode::LinkError);
      (void)index;
      return base::make_err(diag::Reported{});
    }
    bool ready = false;
    {
      PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(ctx.profiler, "lld-startup",
                                               "backend");
      ready = embedded_lld_ready(link.freestanding);
    }
    if (ready) {
      ctx.link_sdk_path = embedded_lld_startup_path();
      return link_with_embedded_lld(ctx, link, object_paths, exe_path);
    }
  }
  const std::string driver =
      link.driver.empty() ? "clang" : std::string(link.driver);
  // A raw MSVC-style driver speaks `/OUT:` rather than `-o`, and
  // nothing else it does resembles a compiler's command line.
  const bool direct = driver.find("lld-link") != std::string::npos ||
                      driver == "link" || driver == "link.exe";
  // The driver's own arguments follow the object, where a library is
  // resolved against it, and stop short of the output, which stays the
  // last word.
  std::vector<std::string> argv;
  argv.reserve(6 + link.args.size() + object_paths.size() + 2);
  argv.emplace_back(driver);
  for (const std::string& object_path : object_paths) {
    argv.emplace_back(object_path);
  }
  for (std::string_view argument : link.args) {
    argv.emplace_back(argument);
  }
  // The sanitizer runtime is the driver's to pull in; one `-fsanitize`
  // spelling names the same set the build instrumented with. The
  // undefined checks trap on their own and need no runtime.
  if ((link.sanitize & pkg::SanitizeAddress) != 0 && !direct) {
    argv.emplace_back("-fsanitize=address");
  }
  const bool target_is_windows =
      ctx.target.triple.find("windows") != std::string_view::npos;
  if (target_is_windows) {
    // The kernel is the only library: no startup objects, no C
    // runtime, and the object's `_start` is the entry the loader
    // calls. A compiler-style driver takes the switches as
    // `-Xlinker` flags it hands straight to the underlying MSVC-style
    // linker; a raw MSVC-style driver takes them as they are, with the
    // library's path left to the caller.
    if (direct) {
      argv.emplace_back("/nodefaultlib");
      argv.emplace_back("/entry:_start");
      argv.emplace_back("/subsystem:console");
    } else {
      argv.emplace_back("-nostdlib");
      argv.emplace_back("-Xlinker");
      argv.emplace_back("/entry:_start");
      argv.emplace_back("-Xlinker");
      argv.emplace_back("/subsystem:console");
      // A bare `kernel32.lib` would be an input file to the driver,
      // which checks that the path exists before the linker ever sees
      // it; `-l` leaves the search to the linker, which knows `LIB`.
      argv.emplace_back("-lkernel32");
    }
  } else if (link.freestanding) {
    // No startup files and no C library; the object's `_start` is the
    // entry. `-static` keeps the driver from asking for a loader the
    // program has no symbols for. No entry switch is passed: the ELF
    // convention names `_start` the entry, which is what the compiler
    // emits, so a compiler driver and a bare linker take the same
    // command line.
    argv.emplace_back("-nostdlib");
    argv.emplace_back("-static");
  }
  if (direct) {
    argv.emplace_back("/OUT:" + exe_path);
  } else {
    argv.emplace_back("-o");
    argv.emplace_back(exe_path);
  }

  base::Result<SpawnOutcome, SpawnError> linked = run_command(argv);
  // The receipt the origin borrows lives to the end of the branch, past
  // the emit that copies it into the diagnostic arena.
  if (linked.is_err()) {
    diag::DiagnosticBuilder builder =
        ctx.bag.build<i18n::Key::PipelineCannotRunSystemCompiler>(
            DiagCode::LinkError);
    SpawnReceipt receipt = spawn_receipt(
        driver, SpawnOutcome{}, std::string_view{}, std::string_view{});
    receipt.output_path = exe_path;
    builder.primary(process_origin_of(receipt));
    (void)builder.emit();
    return base::make_err(diag::Reported{});
  }
  const SpawnOutcome ending = std::move(linked).unwrap();
  if (ending.code != 0 || ending.signaled) {
    diag::DiagnosticBuilder builder =
        ctx.bag.build<i18n::Key::PipelineLinkFailed>(DiagCode::LinkError,
                                                     exe_path);
    SpawnReceipt receipt =
        spawn_receipt(driver, ending, std::string_view{}, std::string_view{});
    receipt.output_path = exe_path;
    builder.primary(process_origin_of(receipt));
    // A driver's flags depend on what the driver is, and the name says
    // less than the failure does. The hint rides the failure, where the
    // driver's own output already lies, and only for the pair no amount
    // of flag shaping can answer: an image format the driver does not
    // write.
    if (target_is_windows && !direct) {
      builder.note<i18n::Key::PipelineLinkNeedsPe>(driver, ctx.target.triple);
    } else if (!target_is_windows && direct) {
      builder.note<i18n::Key::PipelineLinkNeedsElf>(driver, ctx.target.triple);
    }
    (void)builder.emit();
    return base::make_err(diag::Reported{});
  }
  return base::make_ok();
}

// Whether an x86 asm dialect has anything to switch: only the x86
// emitters number their assembly writers, so `--x86-asm-syntax` is a
// no-op everywhere else, and a non-default ask that silently writes
// the one spelling is the warning a reader needs.
void warn_asm_syntax_not_applicable(PipelineContext& ctx) {
  if (ctx.asm_syntax != codegen::AsmSyntax::Intel) {
    return;
  }
  const target::Descriptor* known = target::find(ctx.target.triple);
  if (known != nullptr && (known->arch == "x86_64" || known->arch == "x86")) {
    return;
  }
  const u32 index = ctx.bag.emit<i18n::Key::PipelineAsmSyntaxNotApplicable>(
      DiagCode::AsmSyntaxNotApplicable, ctx.target.triple);
  (void)index;
}

base::Result<std::string, diag::Reported> emit_output(
    PipelineContext& ctx,
    lowering::LoweredPackage& lowered,
    const BuildPlan& plan,
    EmitMode mode,
    const std::string& output_path,
    bool is_lib,
    std::span<const std::string> linked_objects,
    std::span<const source::FileId> closure_ids,
    const std::optional<ObjectCacheEntry>& object_entry = std::nullopt) {
  // One path, so its parent is made once and every mode agrees about it.
  // The linker creates no directories of its own, which left
  // `alcy build -o out/app` failing where the same `-o` for an object
  // worked.
  base::Result<path::Path, path::PathError> parsed =
      path::Path::from_native(output_path);
  if (parsed.is_err()) {
    const u32 index = ctx.bag.emit<i18n::Key::PipelineInvalidOutputPath>(
        DiagCode::IoError, output_path);
    (void)index;
    return base::make_err(diag::Reported{});
  }
  if (ensure_directories(ctx, std::move(parsed).unwrap().parent().as_view())
          .is_err()) {
    return base::make_err(diag::Reported{});
  }

  // One check per emitted assembly output, whichever path reached
  // here: a package build and a single file both land in this one
  // function.
  if (mode == EmitMode::Asm) {
    warn_asm_syntax_not_applicable(ctx);
  }

  base::Result<void, diag::Reported> written =
      [&]() -> base::Result<void, diag::Reported> {
    if (mode == EmitMode::Object) {
      return emit_package_output(ctx, lowered, plan.profile, output_path,
                                 is_lib, codegen::OutputKind::Object, "object");
    }
    if (mode == EmitMode::Asm) {
      return emit_package_output(ctx, lowered, plan.profile, output_path,
                                 is_lib, codegen::OutputKind::Assembly,
                                 "assembly");
    }
    if (mode == EmitMode::LlvmIr) {
      return emit_package_output(ctx, lowered, plan.profile, output_path,
                                 is_lib, codegen::OutputKind::Text, "ir");
    }
    if (mode == EmitMode::LlvmBitcode) {
      return emit_package_output(ctx, lowered, plan.profile, output_path,
                                 is_lib, codegen::OutputKind::Bitcode,
                                 "bitcode");
    }
    if (mode == EmitMode::Ir) {
      return emit_package_ir_text(ctx, lowered, plan.profile, output_path,
                                  closure_ids);
    }
    if (mode == EmitMode::IrBinary) {
      return emit_package_ir_binary(ctx, lowered, plan.profile, output_path,
                                    is_lib, closure_ids);
    }
    // Executable: a backend that writes objects hands them to the linker;
    // one whose output is a final module writes that module and stops.
    if (!backend_supports(ctx.backend, codegen::OutputKind::Object,
                          ctx.target)) {
      return emit_package_output(ctx, lowered, plan.profile, output_path,
                                 is_lib, codegen::OutputKind::Module, "module");
    }
    if (ctx.target.is_wasm() &&
        codegen::is_available(ctx.backend, ctx.target) &&
        !backend_writes_final_module(ctx.backend, ctx.target)) {
      // A wasm executable is one final module, and no wasm linker lives
      // behind this build (puts it at M3). Handing the object
      // to the host driver only surfaces its own confusing error, so
      // name the ways to get a wasm executable instead.
      const u32 index =
          ctx.bag.emit<i18n::Key::PipelineWasmExecutableNeedsModule>(
              DiagCode::UnsupportedOutput, codegen::backend_name(ctx.backend));
      (void)index;
      return base::make_err(diag::Reported{});
    }
    io::TempDir scratch = io::TempDir::create_unique("alcy_build_");
    base::Result<std::vector<std::string>, diag::Reported> objects =
        emit_package_objects(
            ctx, lowered, plan, scratch, is_lib,
            codegen_parts(lowered, plan.profile.optimize(),
                          ctx.requested_jobs(), plan.profile.sanitize,
                          ctx.split_dwarf),
            dwo_name_of(output_path));
    if (objects.is_err()) {
      return base::make_err(diag::Reported{});
    }
    std::vector<std::string> paths = std::move(objects).unwrap();
    if (object_entry.has_value() && !ctx.no_cache && !ctx.split_dwarf) {
      // The parts just written are the entry's bytes: read back, seal
      // under the key, and rename into place. A store that fails leaves
      // the build without a next-time hit, not without an artifact.
      std::vector<std::vector<u8>> parts;
      parts.reserve(paths.size());
      bool readable = true;
      for (const std::string& path : paths) {
        std::string bytes;
        if (!io::try_read_file(path, bytes)) {
          readable = false;
          break;
        }
        parts.emplace_back(bytes.begin(), bytes.end());
      }
      if (readable) {
        PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(
            ctx.profiler, "object-cache-store", "backend");
        (void)cache_store(object_entry->dir, object_entry->path,
                          object_cache_serialize(object_entry->key, parts));
      }
    }
    // The dependencies a summary answered for bring their own objects.
    paths.insert(paths.end(), linked_objects.begin(), linked_objects.end());
    base::Result<void, diag::Reported> linked =
        link_executable(ctx, plan.link, paths, output_path);
    if (linked.is_err()) {
      return linked;
    }
    // The skeleton CU names `main.dwo` relative to the object's
    // directory; place the side file beside the final executable,
    // where a debugger looks for it.
    if (ctx.split_dwarf) {
      std::string dwo;
      if (io::try_read_file(scratch.join(dwo_name_of(output_path)), dwo)) {
        std::vector<u8> bytes(dwo.begin(), dwo.end());
        if (write_output(ctx, "split debug info", output_path + ".dwo", bytes)
                .is_err()) {
          return base::make_err(diag::Reported{});
        }
      }
    }
    return base::make_ok();
  }();
  if (written.is_err()) {
    return base::make_err(std::move(written).unwrap_err());
  }
  return base::make_ok(output_path);
}

// Single-file build: runs the full frontend over one source file, then
// emits an object and links it into an executable.
base::Result<std::string, diag::Reported> build_single_file(
    PipelineContext& ctx,
    std::string_view input,
    std::string_view output,
    const BuildPlan& plan,
    EmitMode mode,
    const StdSelection& selection) {
  base::Result<source::FileId, source::SourceError> file = [&] {
    PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(ctx.profiler, "load", "frontend");
    return ctx.sources.load(input);
  }();
  if (file.is_err()) {
    const source::SourceError reason = std::move(file).unwrap_err();
    // The kind the loader reports is what the reader names: an absent
    // file is a different refusal from one that cannot be opened, and
    // both differ from a path that is no file at all.
    const diag::IoErrorKind kind = reason == source::SourceError::NotFound
                                       ? diag::IoErrorKind::NotFound
                                   : reason == source::SourceError::OpenFailed
                                       ? diag::IoErrorKind::OpenFailed
                                   : reason == source::SourceError::MapFailed
                                       ? diag::IoErrorKind::MapFailed
                                   : reason == source::SourceError::NotRegular
                                       ? diag::IoErrorKind::NotRegular
                                       : diag::IoErrorKind::ReadFailed;
    diag::DiagnosticBuilder builder =
        reason == source::SourceError::NotFound
            ? ctx.bag.build<i18n::Key::PipelineNoSuchFile>(DiagCode::NoSuchFile,
                                                           input)
        : reason == source::SourceError::NotRegular
            ? ctx.bag.build<i18n::Key::PipelineSourceNotRegular>(
                  DiagCode::SourceNotRegular, input)
            : ctx.bag.build<i18n::Key::PipelineCannotRead>(DiagCode::IoError,
                                                           input);
    builder.primary(diag::path_origin(input, diag::PathOperation::Read,
                                      diag::IoError{.kind = kind,
                                                    .system_code = 0,
                                                    .system_message = {},
                                                    .has_system_code = false}));
    (void)builder.emit();
    return base::make_err(diag::Reported{});
  }
  const source::FileId root = std::move(file).unwrap();
  std::string output_path(output);
  if (output.empty()) {
    base::Result<std::string, diag::Reported> derived =
        default_output_path(ctx, input, mode);
    if (derived.is_err()) {
      return base::make_err(diag::Reported{});
    }
    output_path = std::move(derived).unwrap();
  }
  return build_single_root(ctx, root, output_path, plan, mode, selection);
}

namespace {

// One root built alone, before the findings it produced are settled into
// the set a reader sees.
// The name a single-file emission carries: the file stem, so an emitted
// module reads like the source it came from. A name with no stem - the
// host's spelling of standard input, say - is kept as it stands.
std::string module_name_of_file(const std::string_view name) {
  const usize split = path::last_separator(name);
  std::string_view stem =
      split == std::string_view::npos ? name : name.substr(split + 1);
  if (path::has_source_extension(stem)) {
    stem.remove_suffix(path::SOURCE_EXTENSION.size());
  }
  return std::string(stem.empty() ? name : stem);
}

base::Result<std::string, diag::Reported> build_one_root(
    PipelineContext& ctx,
    source::FileId root,
    std::string_view output,
    const BuildPlan& plan,
    EmitMode mode,
    const StdSelection& selection) {
  base::Result<analyzer::ModuleTree, diag::Reported> tree =
      front_end_root(ctx, root, selection);
  if (tree.is_err() || ctx.bag.has_errors()) {
    return base::make_err(diag::Reported{});
  }
  ctx.module_name = module_name_of_file(ctx.sources.name(root).value_or(""));
  base::Result<lowering::LoweredPackage, diag::Reported> package = compile_tree(
      ctx, std::move(tree).unwrap(), plan, mode == EmitMode::Executable,
      ctx.sources.name(root).value_or(std::string_view{}));
  if (package.is_err() || ctx.bag.has_errors()) {
    return base::make_err(diag::Reported{});
  }
  lowering::LoweredPackage lowered = std::move(package).unwrap();
  std::vector<source::FileId> closure_ids;
  closure_ids.reserve(ctx.sources.file_count());
  for (u32 id = 0; id < ctx.sources.file_count(); ++id) {
    closure_ids.push_back(id);
  }
  return emit_output(ctx, lowered, plan, mode, std::string(output), false, {},
                     closure_ids);
}

}  // namespace

base::Result<std::string, diag::Reported> build_single_root(
    PipelineContext& ctx,
    source::FileId root,
    std::string_view output,
    const BuildPlan& plan,
    EmitMode mode,
    const StdSelection& selection) {
  base::Result<std::string, diag::Reported> result =
      build_one_root(ctx, root, output, plan, mode, selection);
  // The checker names a place once per instruction that reads it, so one
  // hazard reaches the bag more than once; a package build and `check`
  // report the set once, and a file built alone has to read the same.
  ctx.bag.dedup();
  return result;
}

// Where a target's cache entries live and what names them: the run
// cache's key and the identity its load checks, over one read of the
// loaded sources. The emit stage salts the same key for its own entry.
std::optional<FrontCache> front_cache_location(PipelineContext& ctx,
                                               const Artifact& target,
                                               bool is_lib,
                                               bool emit_entry,
                                               const path::Path& root,
                                               source::FileId manifest_file) {
  if (ctx.no_cache) {
    return std::nullopt;
  }
  // The cache sits in the shared `out/.cache`, whatever target writes
  // artifacts beside it: the key names the triple, so the entries of two
  // targets never meet.
  const path::Path out_dir = target.cache_dir.has_value()
                                 ? *target.cache_dir
                                 : root.join(path::DEFAULT_OUT_DIR);
  const SourceFiles sources = source_file_table(ctx, target.closure_ids);
  const ir::FileTable files{.names = sources.names, .hashes = sources.hashes};
  const base::Digest128 identity =
      ir::identity_digest(files, ctx.target.width, ctx.version);
  std::vector<std::string_view> feature_views;
  feature_views.reserve(ctx.features.size());
  for (const std::string& feature : ctx.features) {
    feature_views.emplace_back(feature);
  }
  const std::string_view manifest_bytes =
      ctx.sources.bytes(manifest_file).value_or(std::string_view{});
  const base::Digest128 key = cache_key(CacheInputs{
      .files = files,
      .width = ctx.target.width,
      .compiler_version = ctx.version,
      .manifest = manifest_bytes,
      .triple = ctx.target.triple,
      .target_name = target.name,
      .is_lib = is_lib,
      .emit_entry = emit_entry,
      .testing = ctx.testing,
      .freestanding = ctx.freestanding,
      .features = feature_views,
      .opt_level = ctx.profile_facts.opt_level,
      .debug_info = ctx.profile_facts.debug_info,
      .on_panic = ctx.profile_facts.on_panic,
      .overflow_checks = ctx.profile_facts.overflow_checks,
      .asserts = ctx.profile_facts.asserts,
      .summary_digests = ctx.summary_digests,
  });
  return FrontCache{std::string(out_dir.join(".cache").as_view()), key,
                    identity};
}

// The front half of a target's lifecycle - the cache lookup, the compile
// that stores the unoptimized package when the lowering was quiet, and
// the summary a library leaves beside its artifact before optimization
//. The build's target loop and the run path both walk this;
// single-file `compile` lowers through `build_single_root` instead, and
// `check` names no artifact and stops earlier.
base::Result<lowering::LoweredPackage, diag::Reported> lower_target(
    PipelineContext& ctx,
    const PlannedArtifact& planned,
    const path::Path& root,
    source::FileId manifest_file,
    usize diagnostics_before,
    bool* cached_out,
    std::optional<FrontCache>* cache_out) {
  if (cached_out != nullptr) {
    *cached_out = false;
  }
  if (cache_out != nullptr) {
    cache_out->reset();
  }
  Artifact& target = *planned.target;
  const bool is_lib = target.kind == ArtifactKind::Lib;
  const bool emit_entry =
      target.kind == ArtifactKind::Bin && planned.mode == EmitMode::Executable;
  // The cache stores the unoptimized package, so the lookup runs before
  // the frontend and the store runs before the optimizer: a hit and a
  // miss optimize, check, and emit the same way.
  std::optional<lowering::LoweredPackage> cached;
  std::string cache_dir;
  std::string entry;
  const std::optional<FrontCache> location = front_cache_location(
      ctx, target, is_lib, emit_entry, root, manifest_file);
  if (location.has_value()) {
    cache_dir = location->dir;
    entry = cache_entry_path(cache_dir, location->key);
    cached = cache_load(ctx, entry, location->identity);
    if (cached_out != nullptr) {
      *cached_out = cached.has_value();
    }
    ctx.cache_outcome = combine_cache_outcome(
        ctx.cache_outcome,
        cached.has_value() ? CacheOutcome::Hit : CacheOutcome::Miss);
  }
  if (cache_out != nullptr) {
    *cache_out = location;
  }
  if (!cached.has_value()) {
    base::Result<lowering::LoweredPackage, diag::Reported> package =
        compile_tree_unoptimized(ctx, target.tree, emit_entry, target.name);
    if (package.is_err() || ctx.bag.has_errors()) {
      return base::make_err(diag::Reported{});
    }
    // Only a quiet build stores: a hit rebuilds no diagnostics, so a
    // stored entry stays silent when it is read back. The window is
    // this target's own build - the bag the caller started with - not
    // the whole run: in a project, one member's warning sits in the
    // shared bag while the later members compile, and their entries
    // are theirs to earn.
    if (!ctx.no_cache && ctx.bag.size() == diagnostics_before) {
      lowering::LoweredPackage fresh = std::move(package).unwrap();
      cache_store(cache_dir, entry,
                  serialize_package_ir(ctx, fresh, is_lib, target.closure_ids));
      cached = std::move(fresh);
    } else {
      cached = std::move(package).unwrap();
    }
  }
  lowering::LoweredPackage& lowered = *cached;
  // A library's surface is what a dependent resolves against, so the
  // build leaves it beside the artifact, before optimization, where the
  // summary's indices still name the tables it was collected from.
  if (is_lib && !lowered.summary.empty()) {
    base::Result<path::Path, path::PathError> output_path =
        path::Path::from_native(planned.path);
    if (output_path.is_err()) {
      return base::make_err(diag::Reported{});
    }
    const path::Path sidecar = std::move(output_path)
                                   .unwrap()
                                   .parent()
                                   .join(std::string(target.name) + ".summary");
    const std::vector<u8> bytes =
        serialize_package_ir(ctx, lowered, true, target.closure_ids);
    const std::span<const u8> view(bytes.data(), bytes.size());
    if (ensure_directories(ctx, sidecar.parent().as_view()).is_err() ||
        write_output(ctx, "summary", std::string(sidecar.as_view()), view)
            .is_err()) {
      return base::make_err(diag::Reported{});
    }
  }
  return base::make_ok(std::move(lowered));
}

// The back half of the same lifecycle: the middle end, the emission, and
// the link. It runs on a lowered package from `lower_target`, which a run
// may take from the cache as well as a build. The object cache keys off
// the same frontend entry the lowering stored, salted with everything
// that acts between the cached IR and the machine code; a hit skips the
// middle end and the emission both, because the bytes are the ones the
// miss wrote.
base::Result<std::string, diag::Reported> emit_target(
    PipelineContext& ctx,
    const PlannedArtifact& planned,
    const BuildPlan& plan,
    lowering::LoweredPackage& lowered,
    const std::optional<FrontCache>& front_cache) {
  Artifact& target = *planned.target;
  std::optional<ObjectCacheEntry> object_entry;
  std::optional<std::vector<std::vector<u8>>> cached_parts;
  if (front_cache.has_value() && planned.mode == EmitMode::Executable &&
      (ctx.backend == codegen::Backend::Llvm ||
       ctx.backend == codegen::Backend::Direct)) {
    const base::Digest128 object_key = object_cache_key(ObjectCacheInputs{
        .lowered = front_cache->key,
        .opt_level = plan.profile.opt_level,
        .debug_info = effective_debug_info(ctx, codegen::OutputKind::Object,
                                           plan.profile),
        .overflow_checks = plan.profile.overflow_checks,
        .backtrace = plan.profile.on_panic == pkg::OnPanic::Backtrace,
        .optimizations = plan.profile.optimizations,
        .backend = codegen::backend_name(ctx.backend),
    });
    object_entry = ObjectCacheEntry{
        .dir = front_cache->dir,
        .path = object_entry_path(front_cache->dir, object_key),
        .key = object_key,
    };
    {
      PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(ctx.profiler,
                                               "object-cache-load", "backend");
      cached_parts =
          ctx.split_dwarf ? std::nullopt : object_cache_load(*object_entry);
    }
    if (cached_parts.has_value()) {
      io::TempDir scratch = io::TempDir::create_unique("alcy_build_");
      std::vector<std::string> paths;
      for (usize at = 0; at < cached_parts->size(); ++at) {
        const std::string path =
            scratch.join("part" + std::to_string(at) + ".o");
        if (!io::write_file(std::span<const u8>((*cached_parts)[at]), path)) {
          paths.clear();
          break;
        }
        paths.push_back(path);
      }
      if (!paths.empty()) {
        paths.insert(paths.end(), target.linked_objects.begin(),
                     target.linked_objects.end());
        if (link_executable(ctx, plan.link, paths, planned.path).is_err()) {
          return base::make_err(diag::Reported{});
        }
        return base::make_ok(planned.path);
      }
      // A part that would not write back is a miss: emit again, under
      // the entry the miss stores into.
    }
  }

  if ((plan.profile.optimize() &&
       optimize_package(ctx, lowered, plan).is_err()) ||
      ctx.bag.has_errors()) {
    return base::make_err(diag::Reported{});
  }
  return emit_output(ctx, lowered, plan, planned.mode, planned.path,
                     target.kind == ArtifactKind::Lib, target.linked_objects,
                     target.closure_ids, object_entry);
}

base::Result<BuildResult, diag::Reported> build_package(
    PipelineContext& ctx,
    const path::Path& root,
    source::FileId manifest_file,
    std::string_view manifest_name,
    std::string_view output,
    const BuildPlan& plan,
    EmitMode mode,
    const BuildProgressObserver* progress) {
  // The window of diagnostics this package's own build may add before
  // its entries stop being storable: the shared bag outlives one
  // package, so the count at the start is what "quiet" is measured
  // against.
  const usize diagnostics_before = ctx.bag.size();
  std::string package_name;
  std::optional<CachedFrontBuild> cached_front;
  base::Result<std::vector<Artifact>, diag::Reported> targets =
      resolve_artifacts(ctx, root, manifest_file, manifest_name,
                        ArtifactScope::All, &package_name, mode, &cached_front);
  if (targets.is_err() || ctx.bag.has_errors()) {
    return base::make_err(diag::Reported{});
  }
  std::vector<Artifact> resolved = std::move(targets).unwrap();
  if (resolved.size() > 1 && !output.empty()) {
    // One `-o` cannot name two artifacts.
    const u32 index =
        ctx.bag.emit<i18n::Key::PipelineMultipleTargetsWithOutput>(
            DiagCode::NoTargets, output);
    (void)index;
    return base::make_err(diag::Reported{});
  }
  std::vector<PlannedArtifact> planned;
  planned.reserve(resolved.size());
  for (Artifact& target : resolved) {
    // A library has no entry to link, so an executable request becomes
    // an object one.
    const EmitMode target_mode =
        target.kind == ArtifactKind::Lib && mode == EmitMode::Executable
            ? EmitMode::Object
            : mode;
    // A binary that will be linked needs its entry point before the
    // linker sees it.
    if (target_mode == EmitMode::Executable && !cached_front.has_value() &&
        !check_entry_point(ctx, target)) {
      return base::make_err(diag::Reported{});
    }
    std::string output_path;
    if (output.empty()) {
      // Everything a build writes goes to the out/ the scaffold's own
      // `.gitignore` names, whatever the mode: the package's own, or
      // the member's directory under its project's. An object or a
      // module beside the manifest landed outside the one region the
      // compiler told git to ignore, so `git status` reported the
      // build's own output as untracked.
      const path::Path out_dir = target.output_dir.has_value()
                                     ? *target.output_dir
                                     : root.join(path::DEFAULT_OUT_DIR);
      output_path = out_dir
                        .join(std::string(target.name) +
                              suffix_for(ctx.target, target_mode))
                        .as_view();
    } else {
      output_path = std::string(output);
    }
    planned.push_back({&target, target_mode, std::move(output_path)});
  }
  if (progress != nullptr && progress->begin != nullptr) {
    ctx.module_name = package_name;
    progress->begin(progress->ctx, package_name, planned.size(), false);
  }
  for (usize i = 0; i < planned.size(); ++i) {
    for (usize j = i + 1; j < planned.size(); ++j) {
      if (planned[i].path != planned[j].path) {
        continue;
      }
      // Two targets sharing a default name write the same file in every
      // mode but the executable one, and the second silently wins. Refuse
      // the pair before compiling either, naming what collided.
      const Artifact& one = *planned[i].target;
      const Artifact& other = *planned[j].target;
      const Artifact& bin = one.kind == ArtifactKind::Lib ? other : one;
      const Artifact& lib = one.kind == ArtifactKind::Lib ? one : other;
      const u32 index = ctx.bag.emit<i18n::Key::PipelineTargetOutputsCollide>(
          DiagCode::NoTargets, bin.name, lib.name, planned[i].path);
      (void)index;
      return base::make_err(diag::Reported{});
    }
  }
  // The cli reports one artifact per build, so a package with several
  // targets names the first: the binary, resolved ahead of the library.
  bool failed = false;
  bool targets_cached = !planned.empty();
  std::string first_output;
  for (PlannedArtifact& planned_target : planned) {
    bool target_cached = false;
    std::optional<FrontCache> front_cache;
    if (cached_front.has_value()) {
      // The run cache answered before the frontend ran: the reading is
      // the lowered package, and the entry's key names the object
      // cache beside it.
      target_cached = true;
      front_cache = cached_front->front;
    }
    std::optional<lowering::LoweredPackage> lowered;
    if (!cached_front.has_value()) {
      base::Result<lowering::LoweredPackage, diag::Reported> lowered_result =
          lower_target(ctx, planned_target, root, manifest_file,
                       diagnostics_before, &target_cached, &front_cache);
      if (lowered_result.is_err()) {
        failed = true;
        break;
      }
      lowered = std::move(lowered_result).unwrap();
    } else {
      target_cached = true;
    }
    targets_cached = targets_cached && target_cached;
    lowering::LoweredPackage& package =
        cached_front.has_value() ? *cached_front->package : *lowered;
    base::Result<std::string, diag::Reported> written =
        emit_target(ctx, planned_target, plan, package, front_cache);
    if (written.is_err() || ctx.bag.has_errors()) {
      failed = true;
      break;
    }
    if (first_output.empty()) {
      first_output = std::move(written).unwrap();
    }
  }
  // Each target analyzes the shared modules with its own root, so one
  // warning can arrive once per tree; the run renders it once, whether
  // or not a later target failed.
  ctx.bag.dedup();
  if (failed || ctx.bag.has_errors()) {
    return base::make_err(diag::Reported{});
  }
  return base::make_ok(BuildResult{
      .output_path = std::move(first_output),
      .name = std::move(package_name),
      .project = false,
      .count = planned.size(),
      .cached = targets_cached,
  });
}

base::Result<BuildResult, diag::Reported> build_project(
    PipelineContext& ctx,
    const path::Path& root,
    source::FileId manifest_file,
    std::string_view manifest_name,
    std::string_view output,
    const BuildPlan& plan,
    EmitMode mode,
    const BuildProgressObserver* progress) {
  const std::optional<std::string_view> bytes =
      ctx.sources.bytes(manifest_file);
  if (!bytes.has_value()) {
    const u32 index = ctx.bag.emit<i18n::Key::PipelineManifestNotLoaded>(
        DiagCode::IoError, manifest_name);
    (void)index;
    return base::make_err(diag::Reported{});
  }
  base::Result<pkg::ProjectManifest, diag::Reported> parsed =
      pkg::parse_project_manifest(*bytes, manifest_name, manifest_file, ctx.bag,
                                  ctx.arena);
  if (parsed.is_err()) {
    return base::make_err(diag::Reported{});
  }
  const pkg::ProjectManifest project = std::move(parsed).unwrap();
  base::Result<void, pkg::ProjectError> verified =
      pkg::verify_project_manifest(project);
  if (verified.is_err()) {
    pkg::report_project_error(std::move(verified).unwrap_err(), manifest_name,
                              ctx.bag);
    return base::make_err(diag::Reported{});
  }
  std::string project_display_name;
  if (!project.owner.empty()) {
    project_display_name += project.owner;
    project_display_name += '/';
  }
  project_display_name += project.name;
  if (project.package_count == 0) {
    const u32 index = ctx.bag.emit<i18n::Key::PipelineProjectEmpty>(
        DiagCode::NoTargets, manifest_name);
    (void)index;
    return base::make_err(diag::Reported{});
  }
  if (!output.empty()) {
    // One `-o` cannot name every member's artifact.
    const u32 index =
        ctx.bag.emit<i18n::Key::PipelineMultipleTargetsWithOutput>(
            DiagCode::NoTargets, output);
    (void)index;
    return base::make_err(diag::Reported{});
  }
  if (progress != nullptr && progress->begin != nullptr) {
    progress->begin(progress->ctx, project_display_name, project.package_count,
                    true);
  }
  bool project_cached = true;
  for (u32 i = 0; i < project.package_count; ++i) {
    base::Result<ManifestProbe, diag::Reported> probe =
        require_package_manifest(ctx, root.join(project.packages[i]).as_view());
    if (probe.is_err()) {
      return base::make_err(diag::Reported{});
    }
    ManifestProbe member = std::move(probe).unwrap();
    ctx.link_sdk_path.clear();
    const auto started = std::chrono::steady_clock::now();
    base::Result<BuildResult, diag::Reported> built =
        build_package(ctx, member.root, member.manifest, member.manifest_name,
                      {}, plan, mode);
    if (built.is_err()) {
      if (progress != nullptr && progress->member_failed != nullptr) {
        const std::chrono::steady_clock::duration elapsed =
            std::chrono::steady_clock::now() - started;
        progress->member_failed(progress->ctx, project.packages[i],
                                static_cast<u64>(elapsed.count()));
      }
      return base::make_err(diag::Reported{});
    }
    const BuildResult member_result = std::move(built).unwrap();
    project_cached = project_cached && member_result.cached;
    if (progress != nullptr && progress->member_done != nullptr) {
      const std::chrono::steady_clock::duration elapsed =
          std::chrono::steady_clock::now() - started;
      const u64 ns = static_cast<u64>(elapsed.count());
      progress->member_done(progress->ctx, member_result.name, ns,
                            member_result.cached);
    }
  }
  std::string project_name = std::move(project_display_name);
  // A member is not more the build than its siblings, so the project
  // reports the one directory its artifacts share, and names the project
  // rather than any member's output.
  return base::make_ok(BuildResult{
      .output_path = std::string(
          root.join(path::DEFAULT_OUT_DIR).join(ctx.target.triple).as_view()),
      .name = std::move(project_name),
      .project = true,
      .count = project.package_count,
      .cached = project_cached,
  });
}

}  // namespace pipeline

