// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
#pragma once

#include <algorithm>
#include <functional>
#include <memory>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "analyzer/types.h"
#include "base/hash.h"
#include "diag/span.h"
#include "fpag/base/idx.h"
#include "fpag/base/numeric.h"
#include "ir/common.h"
#include "ir/seq_builder.h"

namespace diag {
class DiagBag;
}  // namespace diag

namespace ir {
class StorageBuilder;
class SymbolTable;
struct StorageState;
}  // namespace ir

namespace lowering {

// One local the lowering keeps: the name it binds, the alloca that
// holds it, and its type. The drop pass reads the table to ask what a
// place holds and what to call it in a diagnostic.
struct Local {
  Local(std::string_view name, ir::RegisterIdx addr, ir::TypeIdx type)
      : name(name), addr(addr), type(type), name_key(base::hash64(name)) {}

  std::string_view name;
  ir::RegisterIdx addr;
  ir::TypeIdx type;
  // A parameter's slot holds the caller's value, so its storage outlives
  // the return that ends every other slot of the frame.
  bool is_param = false;
  // The outer local a reference capture borrows, or the same sentinel
  // when the slot is this frame's own. A borrowed capture's place has
  // the outer slot's extent, not the capture list's position.
  u32 outer_index = ~0u;
  // A key of `name`: a walk of a long table settles most entries on an
  // integer compare rather than on the bytes.
  u64 name_key;
  // The locals a reference held here may point into: `p := &n` names n,
  // and a binding from an alias copies what the alias named. Empty when
  // the reference came from a parameter or from a call that kept its
  // input to itself.
  std::vector<u32> referents;
};

// One ownership event the drop pass reads, in lowering
// order. `offset` is the instruction count of the block at the moment
// the event was recorded: a Bind is after the binding's store, a Move
// after the marker, a Store after the store.
struct OwnershipEvent {
  enum class Kind : u8 {
    Bind,
    Move,
    Store,
    StoreElement,
    DropInPlace,
    Discard,
  };
  Kind kind = Kind::Bind;
  u32 local = base::INVALID_IDX;
  std::vector<u32> path;
  ir::BlockIdx block = ir::BlockIdx(0);
  u32 offset = 0;
  u32 seq = 0;
  diag::Span span;
  // DropInPlace, StoreElement, and Discard: the value at this pointer is
  // ended where it stands. A store's place is the address it wrote over,
  // which no path names: the element an index reached, or a slot of it. A
  // Discard's place stays named by its owner, which gives the value up of
  // its own accord, so the end retires nothing the borrow checker reads.
  ir::OperandIdx place = ir::OperandIdx::invalid();
  ir::TypeIdx place_type = ir::TypeIdx(base::INVALID_IDX);
};

// Where a place goes out of scope: a block and a position in it, and
// the locals the scope declared, innermost last. The pass ends them.
struct EndSite {
  ir::BlockIdx block = ir::BlockIdx(0);
  u32 offset = 0;
  u32 seq = 0;
  std::vector<u32> locals;
  diag::Span span;
};

// Whether a type's own structure ends with code, for a type the
// analyzer's table does not size: a walk of the type's shape. A storage
// copy follows the copy back to the declaration the analyzer measured.
[[nodiscard]] bool walks_destructor(std::span<const u8> needs_drop,
                                    const ir::StorageBuilder& builder,
                                    std::span<const u32> type_origins,
                                    ir::TypeIdx type);

// Whether a value of a type ends with code: the analyzer's table
// answers for the types it sized, and a type the lowering interned
// answers only from its structure, following a storage copy back to
// the declaration it came from. Lowering asks this of nearly every
// instruction, so each type's answer is kept.
class DestructorQuery {
 public:
  DestructorQuery(std::span<const u8> needs_drop,
                  const ir::StorageBuilder& builder,
                  const std::vector<u32>& type_origins)
      : needs_drop_(needs_drop),
        builder_(builder),
        type_origins_(type_origins) {}

  [[nodiscard]] bool runs(ir::TypeIdx type) const {
    if (type.idx < needs_drop_.size()) {
      return needs_drop_[type.idx] != 0;
    }
    const usize slot = type.idx - needs_drop_.size();
    if (slot >= interned_.size()) {
      return walks(type);
    }
    const u8 answer = interned_[slot];
    if (answer == 0) {
      return walks(type);
    }
    return answer == 2;
  }

 private:
  // The answer for a type past the end of the analyzer's table: read from
  // the type's structure once and kept.
  [[nodiscard]] bool walks(ir::TypeIdx type) const {
    const usize slot = type.idx - needs_drop_.size();
    if (slot >= interned_.size()) {
      interned_.resize(std::max(slot + 1, interned_.size() * 2), 0);
    }
    const bool answer =
        walks_destructor(needs_drop_, builder_, type_origins_, type);
    interned_[slot] = answer ? 2 : 1;
    return answer;
  }

  std::span<const u8> needs_drop_;
  const ir::StorageBuilder& builder_;
  // A reference, not a span: the table grows while the pass runs, and a
  // span captured at the start would keep reading the old buffer.
  const std::vector<u32>& type_origins_;
  // One byte per type past the end of the analyzer's table, indexed from
  // where it ends: `0` unanswered, `1` no, `2` yes.
  mutable std::vector<u8> interned_;
};

// What the drop pass reads, rewrites, and asks of its caller: the
// journals, the local table, the streams of the function being
// lowered, and nothing of the lowerer's own. The pass owns
// the solving; the caller owns the bookkeeping that the block numbers
// and the instruction spans need.
struct DropElaborationInputs {
  // Whether a type ends with code: a fresh span of the caller's table,
  // which the pass reads through its own per-type memo.
  std::span<const u8> needs_drop;
  // Types that are never moved: their end only ends. A reference, not a
  // span: the caller's table grows while the pass runs.
  const std::vector<u8>& not_movable;
  // Parallel to the type table: whether a type a summary brought in
  // carries a destructor whose body did not cross. Ending one is
  // refused rather than skipped.
  // NOLINTNEXTLINE(readability-redundant-member-init)
  std::span<const u8> summary_drops = {};
  std::span<const analyzer::CheckedModule::DropGlue> drop_glue;
  ir::StorageBuilder& builder;
  diag::DiagBag& bag;
  // Where a diagnostic resolves a type's name.
  const ir::SymbolTable& strings;
  std::span<const Local> locals;
  // The receiver of a destructor. Its end belongs to the destructor's
  // own body, so the walk leaves it alone: there is no way to spell a
  // value that has been partly ended, and the body is where a value
  // that has been is written. No local when the function is
  // not a destructor.
  u32 end_exempt = base::INVALID_IDX;
  std::span<const OwnershipEvent> ownership;
  std::span<const EndSite> end_sites;
  // One span per instruction of the function being lowered; the pass
  // appends one for each instruction it emits.
  std::vector<diag::Span>& instr_spans;
  // The specialization trace each instruction belongs to; the pass
  // appends in step with the spans.
  std::vector<u32>& instr_traces;
  // The streams of the function's blocks, in block order, and the
  // blocks they belong to. The pass rewrites the streams in place.
  std::vector<ir::InstrSeq>& streams;
  std::vector<ir::BlockIdx>& blocks;
  // The number `blocks.front()` carries: a block maps to its stream by
  // the offset of its number from the base.
  u32 base = 0;
  // Where each type copy came from (the lowering's origin links). A
  // reference, not a span: the table grows while the pass runs, and a
  // span captured at the start would keep reading the old buffer.
  const std::vector<u32>& type_origins;
  // Values the caller already interned: its `1` and `0` operands.
  ir::OperandIdx size_one;
  ir::OperandIdx zero_i32;
  // The function the lowering interns for a destructor method; the
  // pass names the module and method the glue table recorded.
  std::function<ir::FunctionIdx(u32 module, u32 method)> drop_method;
  // Reserves a fresh block in the function being lowered; the caller
  // keeps the block bookkeeping in step.
  std::function<ir::BlockIdx()> reserve_block;
};

// The tables the pass builds for one function: its places, blocks,
// points, states, and actions. Every one of them is refilled from empty,
// so the set outlives a single function and is cleared instead of
// rebuilt, which carries each table's capacity across the functions that
// come after it.
class DropWorkingSet {
 public:
  // The rows themselves. Callers hold the set and never read it.
  struct Tables;

  DropWorkingSet();
  ~DropWorkingSet();
  DropWorkingSet(const DropWorkingSet&) = delete;
  DropWorkingSet& operator=(const DropWorkingSet&) = delete;
  DropWorkingSet(DropWorkingSet&&) = delete;
  DropWorkingSet& operator=(DropWorkingSet&&) = delete;

  [[nodiscard]] Tables& tables() { return *tables_; }

 private:
  std::unique_ptr<Tables> tables_;
};

// Solves ownership per place over the function's CFG and places each
// end where the paths still own the value. It rewrites the
// streams the caller handed over, before their blocks are published,
// and reports what it cannot place through the caller's diagnostics.
void elaborate_drops(const DropElaborationInputs& inputs,
                     DropWorkingSet& working);
void elaborate_drops(const DropElaborationInputs& inputs);

// The declaration a copy stands for: the end of the origin chain, so
// a copy of a copy resolves past both. The walk is capped, so corrupt
// data answers with what it reached rather than looping.
[[nodiscard]] ir::TypeIdx canonical_origin(std::span<const u32> type_origins,
                                           ir::TypeIdx type);

// The type a place path names, following the field and element slots
// the path walks. A path that leaves the shape answers the error type.
[[nodiscard]] ir::TypeIdx type_at_path(ir::StorageBuilder& builder,
                                       std::span<const u32> type_origins,
                                       ir::TypeIdx type,
                                       std::span<const u32> path);

// Whether ending a value of the type can run code: an end the analyzer
// measured, or a type that names a parameter, which the substitution
// may turn into one.
[[nodiscard]] bool may_end(std::span<const u8> needs_drop,
                           const ir::StorageBuilder& builder,
                           std::span<const u32> type_origins,
                           ir::TypeIdx type);

// A construct the lowering cannot follow: the detail names it, and the
// build stops where the bag is read.
void emit_internal_error(diag::DiagBag& bag,
                         diag::Span span,
                         std::string_view what);

// A carried body ends a value whose destructor body did not cross with
// its summary: the end cannot run it and skipping it would leak, so the
// build stops and names the type.
void emit_summary_drop_not_carried(diag::DiagBag& bag,
                                   const ir::StorageState& state,
                                   const ir::SymbolTable& strings,
                                   diag::Span span,
                                   ir::TypeIdx type);
}  // namespace lowering
