// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <concepts>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "codegen/target.h"
#include "diag/bag.h"
#include "diag/span.h"
#include "fpag/base/result.h"
#include "fpag/debug/profiler/profiler.h"
#include "ir/common.h"
#include "ir/storage.h"
#include "ir/symbol_table.h"
#include "opt/options.h"
#include "overlay/overlay.h"
#include "pkg/profile.h"

namespace opt {
class OptimizationTable;
}

namespace codegen {

// Which emitter family produces the machine code. The direct family has
// one emitter per target architecture, chosen from the target rather than
// named here; LLVM covers every architecture its build linked. `None` is
// a build that carries no backend at all: `check` still works, and a
// build command reports it rather than producing nothing.
enum class Backend : u8 { None, Llvm, Direct };

// What a backend is asked to write. `Object` is a relocatable object for
// the linker; `Module` is a final module that needs no link (wasm today);
// `Text` and `Bitcode` are the two readable LLVM forms, which only a
// backend with a module to print can answer; `Assembly` is the target's
// textual assembly, which a backend prints from the code it would emit.
enum class OutputKind : u8 { Object, Module, Text, Bitcode, Assembly };

// Which spelling an assembly output uses. The x86 backends print either
// form - the direct emitter and LLVM's own printer alike; the inline asm
// a module carries keeps its own dialect and rides along. Every other
// target has one assembly spelling and ignores this choice.
enum class AsmSyntax : u8 { Att, Intel };

// Why an emission failed. Anything finer lives in the bag the request
// carries; this is what a caller switches on to choose its own message.
enum class EmitError : u8 {
  UnknownTarget,
  CannotEmit,
  CannotOptimize,
  Unsupported,
  NoOptimizer,
};

// What an emission is asked to *do*, beyond the input it reads. These
// are one value rather than fields of the request because only some
// backends act on them - the direct wasm emitter has no middle end, no
// runtime of its own, and no split - and a shared field that one backend
// ignores is a field the next reader has to check.
struct EmitOptions {
  // Whether the entry is `_start` and the link skips the C runtime
  // ; only meaningful with `emit_entry`. The LLVM backend's
  // runtime carries the sequence, so this is what that emitter is asked
  // for.
  bool freestanding = false;
  // The spelling of an `Assembly` output. Defaults to AT&T, the form
  // every assembler reads; Intel is opt-in from the CLI.
  AsmSyntax asm_syntax = AsmSyntax::Att;
  // Whether a panic walks the frame chain and names the frames it can
  //. The native direct backends keep frame pointers and emit the
  // table the walk reads; the direct wasm backend writes the message and
  // its site and no frames.
  bool backtrace = false;
  // The optimization level requested. `o0` runs no middle end
  // anywhere; a backend without one of its own still runs the
  // pipeline's IR passes above `o0` and ignores the gradations.
  opt::OptLevel opt_level = opt::OptLevel::O0;
  // How much debug information the emission carries, already lowered
  // to the most this backend, target and output kind support.
  pkg::DebugInfoLevel debug_info = pkg::DebugInfoLevel::Off;
  // The sanitizers this build instruments with, a pkg::Sanitizer
  // bitmask. A backend that cannot carry them is refused before the
  // emission; the LLVM backend runs the passes, the link adds the
  // runtime.
  u8 sanitize = pkg::SanitizerNone;
  // The resolved optimizer configuration. Backends without a middle end
  // ignore it; the LLVM backend uses it to gate individual features.
  opt::OptimizationOptions optimizations;
  // How many objects code generation may be split into, for a backend
  // that can write more than one. The count follows the program; a
  // profile with no middle end also bounds it by the reader threads.
  u32 parts = 1;
  // How many threads the split may use. A backend that ignores `parts`
  // ignores this too.
  u32 workers = 1;
  debug::Profiler* profiler = nullptr;
  // Whether the emission writes split DWARF: a skeleton CU in the
  // object and the full records in `dwo_name`.
  bool split_dwarf = false;
  // The file name the skeleton CU names as its `.dwo`, relative to
  // the object's own directory.
  std::string_view dwo_name;
};

// The scope index that names no row of the request's scopes: the
// function scope itself.
inline constexpr u32 NO_SCOPE = ~0u;

// One source position a debug record names: a file by index into
// `EmitRequest::debug_files`, and a 1-based line and column. The
// invalid file index marks a position no source file backs (a
// synthesized or cloned body).
struct SourceLocation {
  static constexpr u32 NO_FILE = ~0u;
  u32 file = NO_FILE;
  u32 line = 0;
  u32 column = 0;
};

// One named local a debugger can show: the register holding it, in
// the function that defines that register.
struct DebugVariable {
  ir::FunctionIdx function;
  ir::RegisterIdx reg;
  ir::TypeIdx type;
  str::StringPoolId name = str::EMPTY_STRING_ID;
  SourceLocation decl;
  bool is_param = false;
  // The lexical scope the binding lives in, an index into the
  // request's `debug_scopes`; `NO_SCOPE` names the function scope.
  u32 scope = NO_SCOPE;
};

// One lexical scope a debugger can name: the function whose body
// opened it, its parent (`NO_SCOPE` for the function scope), and the
// place the block's DIE hangs at. Which instructions sit inside is
// the request's `instr_scopes`, computed where the spans are.
struct DebugScope {
  ir::FunctionIdx function;
  u32 parent = NO_SCOPE;
  SourceLocation at;
};

// One emission request. The storage is moved in: the emitter consumes the
// IR, and the proof it carries is what lets the backends trust it. Every
// field here is input, or a question `supports` already answered; what the
// backend is asked to do rides in `options`.
struct EmitRequest {
  ir::VerifiedStorage storage;
  // Source spans parallel to storage instructions, for a backend that
  // reports a construct it cannot encode at the place it was written.
  std::span<const diag::Span> instr_spans;
  // Rendered `file:line:column` spellings parallel to instr_spans, for a
  // backend that names call sites. Empty unless a backtrace asked for
  // them; entries without a site carry the empty name.
  std::span<const str::StringPoolId> instr_site_names;
  ir::SymbolTable* strings = nullptr;
  diag::DiagBag* bag = nullptr;
  Target target;
  // Whether the module owns the program entry: a wrapper around `main`
  // that a binary needs and a library does not.
  bool emit_entry = false;
  // The functions a library's surface names, and the only ones whose
  // symbols stay external: a dependent links by them, and every other
  // definition is this object's own. Nothing means the
  // request names no surface - a binary's object, a relocatable module -
  // and every symbol stays as it is; a surface that names no function is
  // present and empty, and everything is internalized. `emit_entry`
  // still internalizes the whole image. A direct backend roots its own
  // reachability and reads this as the surface alone.
  std::optional<std::span<const ir::FunctionIdx>> exported_functions;
  // What the module is called in the backend: the package name a package
  // build emits, the file stem for a single-file build. The LLVM backend
  // names its module (and, derived from it, the split parts a thin link
  // reads) with it; empty falls back to a neutral default.
  std::string module_name;
  // The build's arithmetic checks, parallel to the storage's
  // instructions; null when the build checks nothing. A
  // backend reads an entry in place of the profile, which never reaches
  // it.
  const overlay::Overlay* overlay = nullptr;
  // Advisory optimization facts, null when release optimization is off.
  // Only the LLVM backend consumes them today.
  const opt::OptimizationTable* facts = nullptr;
  OutputKind kind = OutputKind::Object;
  EmitOptions options;
  // The rendered debug locations, present only when the emission
  // carries debug information (`options.debug_info` above `off`):
  // the file spellings the locations index, one location per
  // instruction and per function, and every named local. Empty spans
  // mean the emission asked for none.
  std::span<const str::StringPoolId> debug_files;
  std::span<const SourceLocation> instr_locations;
  std::span<const SourceLocation> func_locations;
  std::span<const DebugVariable> debug_variables;
  // The lexical scopes, and per instruction the innermost one its
  // span sits in (`NO_SCOPE` for the function scope).
  std::span<const DebugScope> debug_scopes;
  std::span<const u32> instr_scopes;
  // Parallel to the storage's struct types: each struct's field
  // names in declaration order, for the type records `full` builds.
  std::span<const std::span<const str::StringPoolId>> struct_field_names;
  // Where a split-DWARF emission writes its `.dwo` bytes; null when
  // the caller takes no side file.
  std::vector<u8>* dwo_bytes = nullptr;
};

// A backend implementation. `emit` owns the request: the storage moves
// into whatever the emitter builds from it.
template <class Impl>
concept BackendImpl = requires {
  { Impl::ID } -> std::convertible_to<Backend>;
  {
    Impl::supports(std::declval<OutputKind>(), std::declval<const Target&>())
  } -> std::same_as<bool>;
  {
    Impl::emit(std::declval<EmitRequest>())
  } -> std::same_as<base::Result<std::vector<u8>, EmitError>>;
};

// Calls one implementation. The concept is the contract; this is the one
// place a caller spells the implementation type.
template <BackendImpl Impl>
base::Result<std::vector<u8>, EmitError> emit_with(EmitRequest request) {
  return Impl::emit(std::move(request));
}

// The same, answering with every artifact the request produced. A backend
// that can split code generation across objects answers `emit_artifacts`;
// one that always writes a single artifact is answered by `emit` and the
// blob becomes the one artifact.
template <class Impl>
base::Result<std::vector<std::vector<u8>>, EmitError> emit_artifacts_with(
    EmitRequest request) {
  if constexpr (requires(EmitRequest one) {
                  { Impl::emit_artifacts(std::move(one)) };
                }) {
    return Impl::emit_artifacts(std::move(request));
  } else {
    base::Result<std::vector<u8>, EmitError> single =
        Impl::emit(std::move(request));
    if (single.is_err()) {
      return base::make_err(std::move(single).unwrap_err());
    }
    std::vector<std::vector<u8>> artifacts;
    artifacts.push_back(std::move(single).unwrap());
    return base::make_ok(std::move(artifacts));
  }
}

// The name a `--backend` spelling uses, and the reverse. `None` names no
// spelling; an unknown name answers nothing.
[[nodiscard]] std::string_view backend_name(Backend backend);
[[nodiscard]] std::optional<Backend> backend_from_name(std::string_view name);

}  // namespace codegen
