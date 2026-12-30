// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <optional>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "analyzer/types.h"
#include "ast/ast.h"
#include "diag/bag.h"
#include "diag/span.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/debug/profiler/profiler.h"
#include "ir/common.h"
#include "ir/storage.h"
#include "ir/summary.h"
#include "ir/symbol_table.h"
#include "ir/type.h"
#include "source/source.h"

namespace lowering {

// The package root every function scope sits under: a scope index that
// names no row of `debug_scopes`.
inline constexpr u32 NO_SCOPE = ~0u;

// AST-to-IR lowering.
//
// Consumes a checked package (AST items plus resolved signatures) and
// produces verifier-ready IR storage. The checked type table is reused
// in place: the package is taken by value and its state reseeds the
// builder, so type indexes stay identical to the analyzer output.
// AST views and spellings borrow the caller's arena and sources;
// `strings` (owned by the cli) interns function names and string
// literal bytes for backend consumption.
//
// Supported input: functions - literals, locals, struct
// and tuple construction, field access, arithmetic/comparison/cast,
// calls (free, associated, and methods), borrows, blocks, control
// flow, `?`, indexing, enums (including generic instantiations), and
// `const` statics. Anything outside that set diagnoses
// `diag::Stage::Lowering, DiagCode::Unsupported` and fails the lowering (fail
// fast: no dangling references).
//
// Value model (uniform memory, required by codegen's GEP tracking):
// every local and parameter owns an Alloca; aggregates live in memory
// and move through GEP+Load/Store; scalar temporaries are SSA
// registers. Function parameters arrive as entry-block params (lowered
// to PHIs; codegen feeds LLVM args into the entry block) and are
// stored to their allocas on entry. Non-Copy values crossing a move
// position produce a `Move` marker for the borrow checker.
//
// Enum values occupy a slot: an i32 discriminant (the variant index)
// followed by an inline payload area sized and aligned for the widest
// variant. Unit variants store no payload. Matches test the
// discriminant and project a field through the area.
//
// Joins merge through memory (result allocas with per-branch stores),
// never through block parameters, matching what the verifier accepts
// for branch targets.
//
// Runtime hooks (codegen provides the bodies): the expanded
// `panic` calls the runtime panic with `(ptr, len)`; the `io` print
// functions are `comp`-expanded and write through the runtime
// `sys::write`.
// returning never, followed by `Unreachable`.
//
// Ownership analysis consumes LoweredPackage rather than raw storage:
// instruction spans locate diagnostics, and the address table names
// places.
struct LoweredPackage {
  // Verified when lowering built it; borrow checking and the emitter
  // consume this proof instead of re-verifying.
  ir::VerifiedStorage storage;
  // Parallel to storage instrs by InstructionIdx.
  std::vector<diag::Span> instr_spans;
  // No specialization produced this instruction: it was lowered from
  // source. The value of `instr_traces` for such an instruction.
  static constexpr u32 NO_SPECIALIZATION_TRACE = ~0u;
  // The instantiation path of each specialization, innermost first:
  // entry 0 is the call site that produced the clone the instruction
  // lives in, entry 1 the call site that instantiated that clone's
  // source, and so on out to the original body. A specialization of a
  // specialization appends the caller's chain, so one nested route is
  // stored once and every instruction of the clone points at it.
  // Memoized specializations keep the first path that produced them.
  // A chain ends at a summary-carried body: the library's own call
  // sites are not in this compilation.
  std::vector<std::vector<diag::Span>> specialization_traces;
  // Parallel to storage instrs: the specialization trace each
  // instruction belongs to, NO_SPECIALIZATION_TRACE for one lowered
  // from source. The chains live in specialization_traces; an
  // instruction never copies one.
  std::vector<u32> instr_traces;
  // Alloca additions: address, bound name, and whether it backs a
  // parameter (escape analysis treats parameters as external roots)
  // or a borrowed capture (which it treats as derived from outside,
  // so a move through one is refused).
  struct AddrInfo {
    ir::RegisterIdx addr;
    std::string_view name;
    bool is_param = false;
    bool is_capture = false;
  };
  std::vector<AddrInfo> addr_names;
  // Lowered concrete functions from prelude modules. Reported counts
  // exclude them, matching files and modules. A prelude parametric
  // body is not a source function either, and counts through the
  // storage's parametric list.
  usize prelude_functions = 0;
  // The package's public surface, for the summary a dependent reads
  // Empty when the package has no public items.
  std::vector<ir::SummaryEntry> summary;
  // The field names the summary rows point into, one run per nominal
  // row; the rows borrow them. Growing the container moves the runs,
  // which keeps each run's own buffer where the rows point.
  std::vector<std::vector<ir::SummaryField>> summary_fields;
  // Where each type copy came from, which types carry a destructor,
  // and which are never moved. The borrow pass reads them:
  // a move of a `Copy` type is a copy, which only the destructor table
  // can tell.
  // The origin each interned copy came from, parallel to the type table
  // with INVALID_IDX for the types that are their own origin.
  std::vector<u32> type_origins;
  std::vector<u8> not_movable;
  std::vector<u8> needs_drop;
  // One named local a debugger can show: the alloca register holding
  // it, its type, and where it was bound. Recorded beside `addr_names`
  // at each binding; unnamed temporaries, captures, and synthesized
  // bindings never land here. Function attribution is derived from
  // the register's defining instruction, so clones record theirs the
  // same way.
  struct DebugVar {
    ir::RegisterIdx addr;
    ir::TypeIdx type;
    std::string_view name;
    diag::Span decl;
    bool is_param = false;
    // The lexical scope the binding lives in, an index into
    // `debug_scopes`. The package's root, `NO_SCOPE`, names the
    // function scope itself.
    u32 scope = NO_SCOPE;
  };
  std::vector<DebugVar> debug_vars;
  // The lexical scopes a debugger can name: one row per source block
  // that binds, nested by `parent`. Function attribution is the body
  // the block lowered in, so a clone's copies of its source's
  // variables share the same rows.
  struct DebugScope {
    ir::FunctionIdx function;
    u32 parent = NO_SCOPE;
    diag::Span span;
    u32 line = 0;
    u32 column = 0;
  };
  std::vector<DebugScope> debug_scopes;
  // Parallel to the storage's functions: where each function was
  // declared. Functions no source place declared (clones, synthesized
  // bodies) carry an unknown-file span.
  std::vector<diag::Span> func_spans;
  // Parallel to the storage's struct types: each struct's field names
  // in declaration order, from the declaration every instantiation
  // of it came from. Empty for a struct no declaration backs.
  std::vector<std::vector<std::string_view>> struct_field_names;
};

// How many functions one package may reserve. A package that needs more
// is refused with a diagnostic rather than left to exhaust memory: the
// entry table, the per-function caches, and the work list are
// package-sized. Lowering a plain function costs about five microseconds
// and 1.4 KiB measured, so this many keeps those tables under
// 200 MiB.
inline constexpr usize MAX_FUNCTIONS = 65536;

// The budget is a parameter so a caller - a case that has to spend it -
// can say how much it wants rather than generating a package of that
// size.
// `checked_out`, when given, receives the package this call consumed.
// `types` moved into the builder that seeded lowering; on exits after
// lowering ran, `not_movable` and `needs_drop` moved into the result.
// The remaining checked metadata needs no second analysis or clone.
// Set on every exit. `recovered_types_out`, when given, receives the
// unverified type tables on a failed exit so a type-only reader can
// still answer; it is untouched on success. `asserts` is the resolved
// profile's answer for whether `debug_assert` expands to a check.
base::Result<LoweredPackage, diag::Reported> lower_package(
    analyzer::CheckedPackage package,
    ir::PointerWidth width,
    std::string_view arch,
    ast::AstArena& ast,
    ir::SymbolTable& strings,
    diag::DiagBag& bag,
    debug::Profiler* profiler = nullptr,
    const source::SourceManager* sources = nullptr,
    usize max_functions = MAX_FUNCTIONS,
    std::optional<analyzer::CheckedPackage>* checked_out = nullptr,
    ir::StorageState* recovered_types_out = nullptr,
    bool asserts = true);

}  // namespace lowering
