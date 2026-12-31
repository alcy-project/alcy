// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "codegen/backend.h"
#include "codegen/llvm/target.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/debug/profiler/profiler.h"
#include "opt/options.h"

namespace llvm {
class Module;
enum class OptimizationLevel;
enum class CodeGenOptLevel;
struct PipelineTuningOptions;
}  // namespace llvm

namespace codegen::llvm {

// The default inliner budget leaves small helpers as calls, so their
// bounds checks cannot fold across the call boundary. The release
// levels (`o2` and `o3`) use this budget in both the whole-module and
// the per-part middle ends; the other levels keep the pipeline
// builder's own thresholds.
inline constexpr i32 RELEASE_INLINER_THRESHOLD = 2000;

// The pipeline and code-generation levels a requested level names,
// and the inliner tuning the release levels run with.
::llvm::OptimizationLevel pipeline_level(opt::OptLevel level);
::llvm::CodeGenOptLevel codegen_level(opt::OptLevel level);
void tune_pipeline(::llvm::PipelineTuningOptions& tuning, opt::OptLevel level);
// The baseline target is what the host guarantees, not a
// micro-architecture the binary may not run on.
inline constexpr char GENERIC_CPU[] = "generic";

enum class ObjectEmitError : u8 {
  UnknownTriple,
  NoTargetMachine,
  CannotEmit,
};

// Prepares `module` for `target`: registers the linked backends, resolves
// the target machine, and sets the module's triple and data layout. It
// must run before the IR emitter, not after: the emitter reads the layout
// for `TypeSizeOf` and `TypeAlignOf`, and a module that still carries
// LLVM's default layout answers those for the host.
//
// Every entry point below configures the module itself, so this is only
// for a caller that emits between the two - which the pipeline does.
base::Result<void, ObjectEmitError> configure_target(::llvm::Module& module,
                                                     const Target& target);

// Emits a relocatable object file for the module. Only targets linked into
// the binary are available; anything else reports UnknownTriple without
// touching the module.
//
// The module arrives as it will be emitted: optimization is
// optimize_module's job, run by the caller beforehand, so that every
// consumer of a module sees the same one.
base::Result<std::vector<u8>, ObjectEmitError> emit_object(
    ::llvm::Module& module,
    const Target& target,
    debug::Profiler* profiler,
    opt::OptLevel level,
    AsmSyntax syntax = AsmSyntax::Att,
    std::string_view split_dwarf_file = {},
    std::vector<u8>* dwo_out = nullptr);

// Emits the module as its target's textual assembly, from the same target
// machine and pass pipeline as emit_object. Only the streamer's file type
// differs, so the two answers describe the same generated code.
//
// `syntax` is the spelling the instructions print in. Only the x86 target
// has two writers; every other target this build links has one, and keeps
// it whatever this asks for.
base::Result<std::vector<u8>, ObjectEmitError> emit_assembly(
    ::llvm::Module& module,
    const Target& target,
    debug::Profiler* profiler,
    opt::OptLevel level,
    AsmSyntax syntax = AsmSyntax::Att);

// A freestanding program has no libc for the pipeline to synthesize
// calls to; passing true says so.
//
// Runs the middle-end pipeline at `level` over the module in place.
// The module must verify clean; the pipeline preserves that. Unknown
// triples fail the same way emission does.
//
// With a profiler, each pass run gets its own event under "llvm-pass":
// an optimized pipeline is hundreds of runs, and the cheapest part of
// a release build hides there. Without one - tests that only ask
// whether the pipeline ran - nothing is recorded.
base::Result<void, ObjectEmitError> optimize_module(::llvm::Module& module,
                                                    const Target& target,
                                                    debug::Profiler* profiler,
                                                    opt::OptLevel level,
                                                    bool freestanding = false);

// Cross-function inlining before a module is split. Cheaper than the
// full pipeline, but keeps the inlining decisions that the parts need.
base::Result<void, ObjectEmitError> inline_module(::llvm::Module& module,
                                                  const Target& target,
                                                  opt::OptLevel level);

// Instruments the module with the sanitizers `sanitize` names, a
// pkg::Sanitizer bitmask. The passes add the checks and the module
// constructors; the runtime the checks call is the link's share.
base::Result<void, ObjectEmitError> sanitize_module(::llvm::Module& module,
                                                    debug::Profiler* profiler,
                                                    u8 sanitize);

// The module as LLVM's textual IR. This is the only output that can be
// read, diffed, and checked by a tool outside this compiler: an object
// file is written straight from a TargetMachine, so nothing but the
// compiler itself can say what is in it. It also stops before code
// generation, so it is the one output that does not need a target.
//
// Infallible: printing a module to a string cannot fail.
std::string emit_ir(::llvm::Module& module);

// The module as LLVM's bitcode: the same content emit_ir prints, written
// in the binary form that `llvm-dis` and a linker read directly instead of
// parsing text first. Like emit_ir it stops before code generation, so it
// needs no target.
//
// Infallible: it is written to memory, and nothing there can fail.
std::vector<u8> emit_bitcode(::llvm::Module& module);

}  // namespace codegen::llvm
