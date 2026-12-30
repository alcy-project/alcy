// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
#pragma once

#include <deque>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "analyzer/comp_eval.h"
#include "analyzer/fmt.h"
#include "analyzer/resolve.h"
#include "analyzer/types.h"
#include "ast/ast.h"
#include "base/name.h"
#include "base/nesting.h"
#include "comp/comp_value.h"
#include "diag/bag.h"
#include "diag/render.h"
#include "diag/span.h"
#include "fpag/base/idx.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/debug/profiler/profile_scope.h"
#include "fpag/debug/profiler/profiler.h"
#include "ir/common.h"
#include "ir/function.h"
#include "ir/instruction_flags.h"
#include "ir/opcode.h"
#include "ir/parametric.h"
#include "ir/seq_builder.h"
#include "ir/storage.h"
#include "ir/storage_builder.h"
#include "ir/symbol_table.h"
#include "ir/type.h"
#include "ir/verifier.h"
#include "lowering/drop_elaboration.h"
#include "lowering/lowering.h"
#include "source/source.h"

namespace lowering {

// A lowered value: either an SSA operand or the address of one.
// Places stay in address form so moves and borrows observe origins.
struct Val {
  ir::OperandIdx op;
  ir::TypeIdx type;
  bool address = false;
  bool place = false;
  // A place named through a shared or exclusive reference: the value it
  // holds belongs to whoever took the reference, so reading it out as a
  // value would take what that owner still ends.
  bool borrowed = false;
};

// Hashes a specialization key from the bytes alone, so a lookup may pass the
// view a key was built in without a string to hold it.
struct FnKeyHash {
  using is_transparent = void;
  usize operator()(std::string_view key) const {
    return std::hash<std::string_view>{}(key);
  }
};

// The name a synthesized drop body binds its parameter to: the address
// table keeps the view, so it must outlive the pass.
inline constexpr std::string_view DROP_VALUE_NAME = "value";
// The local count above which a lookup settles entries on a key of the
// name: below it a walk reads so few names that a key costs more than the
// names it saves.
inline constexpr usize LOCAL_KEY_LIMIT = 8;

class Lowerer {
 public:
  analyzer::CheckedPackage pkg;
  ir::StorageBuilder builder;
  ir::PointerWidth width;
  // The target's architecture, as the triple names it (`x86_64`,
  // `riscv64`, ...). Only the arch check for inline asm reads it.
  std::string_view arch;
  // How many functions this run may reserve, the prelude's included.
  usize max_functions;
  ast::AstArena& ast;
  ir::SymbolTable& strings;
  diag::DiagBag& bag;
  bool failed = false;
  // The names this pass will intern in one gather, and the synthesized ones
  // whose bytes have to outlive the recording: a closure name is not the
  // source's, so it waits in the deque until the gather copies it.
  std::vector<ir::SymbolTable::Bins> name_bins_{ir::SymbolTable::Bins{}};
  std::deque<std::string> synth_names_;
  // Set once the shared table has no room for another name; the loop
  // that saw it stops and `lower_package` refuses the package.
  bool name_table_exhausted_ = false;
  // Where the trace events go, or nothing. Set where the lowerer is
  // constructed - `lower_package` - and read by the function loop here.
  debug::Profiler* profiler = nullptr;
  // The sources the spans point into, or nothing. Set where the lowerer
  // is constructed; a runtime panic names its site through these bytes.
  const source::SourceManager* sources = nullptr;
  // Whether `debug_assert` expands to a check in this build: the
  // resolved profile's `asserts` key. Set beside `sources` in
  // `lower_package`.
  bool asserts = true;

  // Side tables for ownership analysis: every emitted instruction
  // records its source span, and every address alloca records the
  // bound name (for diagnostics; analysis needs only identity).
  diag::Span cur_span_{};
  std::vector<diag::Span> instr_spans_;
  // Parallel to instr_spans_: the specialization trace each
  // instruction belongs to, NO_SPECIALIZATION_TRACE for source code.
  // The chains themselves live in specialization_traces_, shared per
  // clone.
  std::vector<u32> instr_traces_;
  std::vector<std::vector<diag::Span>> specialization_traces_;
  // Clone function index -> row in specialization_traces_. A source
  // body lowered directly has no row; a summary-carried body has none
  // either, so a clone of it records the one instantiation span it
  // knows.
  std::unordered_map<u32, u32> trace_by_function_;
  std::vector<LoweredPackage::AddrInfo> addr_names_;
  // The debugger's view of the bindings above, recorded beside them.
  std::vector<LoweredPackage::DebugVar> debug_vars_;
  // The lexical scopes the bindings live in, and the scope the body
  // being lowered is inside: a block that binds opens one, and every
  // binding captures it. The root names the function scope itself.
  std::vector<LoweredPackage::DebugScope> debug_scopes_;
  u32 current_scope_ = NO_SCOPE;
  // The function index the body being lowered publishes, which a
  // scope names.
  ir::FunctionIdx body_fn_ = ir::FunctionIdx::invalid();
  // Register index -> position in `debug_vars_`, built beside
  // `addr_name_positions_` so a clone can copy its source's record.
  std::vector<u32> debug_var_positions_;
  // Where the body being lowered was declared, published into
  // `func_spans_` when the body publishes.
  diag::Span body_def_span_{};
  std::vector<diag::Span> func_spans_;
  // Register index -> position in `addr_names_`. Built once before the
  // first body is cloned: a clone's sources are bodies the original
  // lowering recorded, and a clone appends its own allocas past the
  // index, which are never sources of a further clone.
  std::vector<u32> addr_name_positions_;

  // Compile-time values and their integer semantics live in the comp
  // component; the lowerer is one of its two readers.
  using CompValue = comp::CompValue;
  using CompVal = comp::CompVal;
  using CompScope = comp::CompScope;

  struct FnEntry {
    ast::ItemIdx item = ast::ItemIdx::invalid();
    ir::FunctionIdx idx = ir::FunctionIdx(base::INVALID_IDX);
    u32 mod = 0;
    std::string name;
    // The name's handle, interned where the entry is made: the source's own
    // bytes when the name came from one, a copy when it was synthesized. The
    // string above is for the profile scopes, which name a function by its
    // spelling.
    str::StringPoolId name_id = str::INVALID_STRING_POOL_ID;
    std::vector<ir::TypeIdx> params;
    ir::TypeIdx ret = ir::TypeIdx(base::INVALID_IDX);
    // Generic instantiation lowered under (NO_INST for plain code).
    u32 inst = analyzer::NO_INST;
    // The definition-site body of a generic item: lowered once with
    // `Param` types and cloned per instantiation, so no source
    // function stands for it.
    bool parametric = false;
    // What the symbol names. A method and an associated function share
    // an item, so the kind comes from the signature, not the item.
    ir::SymbolKind kind = ir::SymbolKind::Free;
    // The source declaration's inline hint, carried to the symbol.
    ir::InlineKind inline_kind = ir::InlineKind::None;
    // An `extern "C" fn` definition: the linker-visible name is the
    // written one. Generic instantiations stay mangled, so only a
    // non-generic definition exports its name.
    bool c_export = false;
    // A `#[mangle(never)]` definition: the written name is the symbol,
    // under whatever convention the declaration carries.
    bool never_mangled = false;
    // Type arguments of the instantiation, for the symbol.
    std::vector<ir::TypeIdx> generics;
    // The nominal a member belongs to, for the symbol.
    ir::TypeIdx owner = ir::TypeIdx(base::INVALID_IDX);
    // Comp argument values in formal-parameter order.
    std::vector<CompVal> comp_args;
    // A closure body to compile instead of an item: the literal or
    // coercion expression that reserved this entry. Invalid for
    // declared functions.
    ast::ExprIdx closure = ast::ExprIdx::invalid();
  };
  std::vector<FnEntry> fns;
  // The literal a closure nominal names: the function type a value of
  // the type coerces to and the code it calls. Resolved once per type.
  struct ClosureEntry {
    ir::TypeIdx self = ir::TypeIdx::invalid();
    ir::TypeIdx func = ir::TypeIdx::invalid();
    ir::FunctionIdx fn = ir::FunctionIdx(base::INVALID_IDX);
  };
  // Whether a resolved closure entry carries the code a call needs:
  // the registered function and the signature a view coerces to.
  bool closure_has_code(const ClosureEntry* entry) const;
  std::vector<ClosureEntry> closure_entries_;
  // Closure nominal -> position in `closure_entries_`, so a move marker
  // asks once per type instead of scanning the entries.
  std::unordered_map<u32, u32> closure_entry_by_type_;
  // Closure nominal -> (module, position in the module's closures). The
  // literals are fixed once checking finished, so the index is built on
  // the first miss and shared by every later question.
  std::unordered_map<u32, std::pair<u32, u32>> closure_lit_by_type_;
  bool closure_literals_indexed_ = false;
  // Reservation order matches lowering order (FIFO worklist), so
  // reserved indexes line up with storage positions.
  std::vector<usize> worklist_;
  // Per-function comp bindings (comp parameters); cleared per body.
  std::vector<std::pair<std::string_view, CompVal>> comp_scope_;
  // The compile-time evaluator; the entry points below delegate to it.
  analyzer::CompEval comp_;
  // Lowered concrete prelude functions, excluded from reported
  // counts.
  usize prelude_functions_ = 0;
  // Instantiation under lowering; the comp evaluator is seeded with it
  // and side-table lookups match this context.
  u32 cur_inst_ = analyzer::NO_INST;

  struct ExtEntry {
    // Owned: a caller may spell the name with a temporary (a runtime
    // symbol is built per call), so a view would dangle.
    std::string name;
    ir::ExternalFunctionIdx idx;
  };
  std::vector<ExtEntry> exts;

  // Per-function state.
  u32 module = 0;
  std::vector<Local> locals;
  // The locals whose type can end code, in creation order, and how many
  // of `locals` the index covers. A local's type never changes, so the
  // answer is asked once per local; an end site starts from this index
  // instead of walking every local the function holds.
  std::vector<u32> end_capable;
  usize end_capable_synced = 0;
  // The views of a table of locals long enough to pay for them: the first
  // local that holds each register, and the locals that bind each name
  // key in lowering order.
  struct LocalIndex {
    std::unordered_map<u32, u32> by_reg;
    std::unordered_map<u64, std::vector<u32>> by_key;
    // How many of the table's locals the views cover.
    usize indexed = 0;
  };
  mutable std::unique_ptr<LocalIndex> local_index_;
  // The locals borrowed while a value was lowered, in order: a statement
  // reads the tail its own lowering added.
  std::vector<u32> borrow_sources;
  // Bounds the recursive tree walk; see base::MAX_NESTING. The analyzer
  // rejects a tree this deep before lowering sees it, so tripping this
  // means the budget is the only thing between a hostile input and the
  // stack.
  base::NestingGuard nesting_{base::MAX_NESTING};
  bool reported_too_deep_ = false;
  // True once the budget is spent, so a lowered value can be reported
  // without a span at hand.
  bool nesting_exhausted() const { return nesting_.exhausted(); }
  bool report_nesting(diag::Span span);
  // Instruction streams by reserved block: reservation order matches
  // creation order, so reserved indexes line up with storage positions.
  std::vector<ir::InstrSeq> streams_;
  std::vector<ir::InstructionIdx> stream_last_;
  std::vector<ir::BlockIdx> fn_blocks_;
  ir::BlockIdx cur_{base::INVALID_IDX};
  u32 block_next_ = 0;
  u32 fn_block_base_ = 0;
  bool binding_param_ = false;
  // A loop's branch target and where its body's locals begin. A branch
  // out of the body skips the body's own drop point, so break and
  // continue end those locals from this mark. The innermost block's mark
  // is not enough: the branch usually sits in a nested block.
  struct LoopTarget {
    ir::BlockIdx block;
    u32 drops = 0;
  };
  std::vector<LoopTarget> break_targets_;
  std::vector<LoopTarget> continue_targets_;
  // The copy walk's path of shapes it is inside, kept across queries. The
  // path is empty between them: a walk pushes as it descends and pops as it
  // returns.
  std::vector<u32> copy_inside_;
  // What the copy walk answered for each type, 0 while unasked, 1 for Copy
  // and 2 otherwise. A type's copy-ness is fixed once the package's drop
  // tables are built, and the bodies ask about the same few types many
  // times, so the walk runs once per type instead of once per question.
  std::vector<u8> copy_memo_;
  // What the borrow walk answered for each type, 0 while unasked, 1 when the
  // type carries a borrow and 2 otherwise. Types are asked about far more
  // often than they are interned, so the walk runs once per type.
  mutable std::vector<u8> borrow_memo_;
  // What the signature walk answered for each type, 0 while unasked, 1 when
  // the type names a parameter and 2 otherwise. A type node is appended and
  // never rewritten, so an answer stays true for the index it holds.
  std::vector<u8> param_memo_;
  [[gnu::always_inline]] static bool is_block_terminator(ir::Opcode op) {
    return op == ir::Opcode::Br || op == ir::Opcode::CondBr ||
           op == ir::Opcode::Switch || op == ir::Opcode::Ret ||
           op == ir::Opcode::Unreachable;
  }
  usize at(ir::BlockIdx block) const { return block.idx - fn_block_base_; }
  [[gnu::always_inline]] ir::BlockIdx reserve_block() {
    streams_.emplace_back();
    stream_last_.emplace_back(base::INVALID_IDX);
    fn_blocks_.emplace_back(block_next_++);
    return fn_blocks_.back();
  }
  void switch_to(ir::BlockIdx block);
  bool terminated(ir::BlockIdx block);
  bool terminated_cur() {
    const ir::InstructionIdx last = stream_last_[at(cur_)];
    return last.is_valid() &&
           is_block_terminator(builder.state().instrs[last].op);
  }
  // Ends reserved blocks a divergent condition leaves behind: the paths
  // they would have carried never run, so an unreachable terminator is
  // their whole body. The current block is restored.
  void seal_blocks(std::initializer_list<ir::BlockIdx> blocks);
  // The value an expression answers with when a subexpression failed or
  // ended the block: the error type for a failure, the never type for a
  // divergence. A caller that still has instructions to emit returns
  // this instead of touching a block that already carries its
  // terminator.
  Val stopped_value();

  ir::OperandIdx size_one = ir::OperandIdx(0);
  ir::OperandIdx zero_i32 = ir::OperandIdx(0);
  Lowerer(analyzer::CheckedPackage package,
          ir::PointerWidth width,
          std::string_view arch,
          ast::AstArena& ast,
          ir::SymbolTable& strings,
          diag::DiagBag& bag,
          usize max_functions,
          debug::Profiler* profiler = nullptr);
  void unsupported(diag::Span span, std::string_view what);
  void internal(diag::Span span, std::string_view what);
  // A carried generic body ends a value whose destructor's body did
  // not cross with the summary: the end cannot run there, and skipping
  // it would leak, so the build stops and names what did not cross
  void summary_drop_not_carried(diag::Span span, ir::TypeIdx type);
  // A constant expression overflowed its type; the diagnostic names
  // the rule rather than calling the program unsupported. The trace
  // is the evaluator's call path, innermost first, emitted as
  // evaluation annotations.
  void comp_overflow(diag::Span span, std::span<const diag::Span> trace = {});
  void comp_div_zero(diag::Span span, std::span<const diag::Span> trace = {});
  void comp_oob(diag::Span span, std::span<const diag::Span> trace = {});
  void comp_budget(diag::Span span, std::span<const diag::Span> trace = {});
  void comp_expansion_cap(diag::Span span);
  // The evaluator reached an operation it cannot follow, so the value
  // is not known at compile time; the detail names the operation.
  void comp_not_evaluable(diag::Span span,
                          std::string_view what,
                          std::span<const diag::Span> trace = {});
  ir::TypeIdx error_type();
  // A type's copy-ness is asked about repeatedly, so the memo hit is here
  // and only the walk behind the first question stays out of line.
  bool is_copy(ir::TypeIdx type) {
    constexpr u8 COPY = 1;
    const usize index = type.idx;
    if (index < copy_memo_.size()) {
      const u8 memo = copy_memo_[index];
      if (memo != 0) {
        return memo == COPY;
      }
    }
    return is_copy_slow(type);
  }
  bool is_copy_slow(ir::TypeIdx type);
  // A zero-sized type has no storage. The frontend normalizes every use
  // of one so the backends never see a zero-byte access or allocation.
  bool is_zst(ir::TypeIdx type) const;
  ir::TypeTag tag_of(ir::TypeIdx idx) const {
    return builder.state().types[idx].tag;
  }
  bool is_ref_tag(ir::TypeTag tag) const;
  // Whether a callee handed a place through such a parameter can write
  // into it, which is what lets it leave a value there.
  static bool can_write_through(ir::TypeTag tag);
  ir::RegisterIdx claim_reg();
  // Appending one operand is the whole body, so the callers in other
  // translation units take it inline.
  ir::OperandIdx to_operand(ir::RegisterIdx reg, ir::TypeIdx type) {
    return builder.operand(ir::Operand::from_register(reg, type));
  }
  ir::OperandIdx to_operand(ir::ImmutableIdx imm, ir::TypeIdx type) {
    return builder.operand(ir::Operand::from_immutable(imm, type));
  }
  // Operands are a view: an instruction carries one to three indices,
  // so building a vector for the common case allocated on every emit.
  // A braced list reaches the same implementation without one.
  // An instruction names its operands as a consecutive range of the table. A
  // lone operand is a range by itself, and lowering builds the operands of an
  // instruction right before emitting it, so a wider range reuses the tail it
  // sits at; the operands of an input built earlier are re-appended instead,
  // which leaves them fresh and contiguous.
  [[gnu::always_inline]] ir::OperandIdxRange operand_range(
      std::span<const ir::OperandIdx> ops) {
    const u32 width = static_cast<u32>(ops.size());
    if (width == 1) {
      return {ops[0], width};
    }
    const usize count = builder.state().operands.size();
    if (width > 1 && width <= count && ops[0].idx == count - width) {
      bool consecutive = true;
      for (u32 offset = 1; offset < width; ++offset) {
        if (ops[offset].idx != ops[0].idx + offset) {
          consecutive = false;
          break;
        }
      }
      if (consecutive) {
        return {ops[0], width};
      }
    }
    for (ir::OperandIdx op_idx : ops) {
      builder.operand(ir::Operand(builder.state().operands[op_idx]));
    }
    return {ir::OperandIdx(static_cast<u32>(count)), width};
  }
  ir::RegisterIdx emit(ir::Opcode op,
                       ir::TypeIdx type,
                       std::span<const ir::OperandIdx> ops,
                       ir::InstructionFlags flags = {});
  ir::RegisterIdx emit(ir::Opcode op,
                       ir::TypeIdx type,
                       std::initializer_list<ir::OperandIdx> ops,
                       ir::InstructionFlags flags = {});
  void emit_void(ir::Opcode op,
                 std::span<const ir::OperandIdx> ops,
                 ir::InstructionFlags flags = {},
                 ir::TypeIdx measure = ir::TypeIdx::invalid());
  void emit_void(ir::Opcode op,
                 std::initializer_list<ir::OperandIdx> ops,
                 ir::InstructionFlags flags = {},
                 ir::TypeIdx measure = ir::TypeIdx::invalid());
  // Emits a type query, which measures a type instead of consuming
  // operands: the measured type rides on the instruction.
  ir::RegisterIdx emit_type_query(ir::Opcode op, ir::TypeIdx measure);
  // Type arguments the checker bound to a generic function or
  // intrinsic, or empty for a non-generic item.
  const std::vector<ir::TypeIdx>& fn_instance_args(u32 module,
                                                   u32 sig_index) const;

  struct SpanGuard {
    Lowerer* lowerer;
    diag::Span previous;
    SpanGuard(Lowerer* lowerer, diag::Span previous)
        : lowerer(lowerer), previous(previous) {}
    ~SpanGuard() { lowerer->cur_span_ = previous; }
  };
  // A place is read out only where the IR needs the value itself, and a
  // value is most of what the callers pass, so the test that settles that
  // case sits at the call and only the load behind it stays out of line.
  [[gnu::always_inline]] Val materialize(Val v) {
    if (!v.address || tag_of(v.type) == ir::TypeTag::Never) {
      return v;
    }
    return materialize_slow(v);
  }
  Val materialize_slow(Val v);
  Val address_of(Val v);
  // Emits the borrow pass's marker for a consumed place. The drop
  // walk's event is separate because a point may record the move
  // before the read that consumes it: a match's arms read the
  // payload, so its move has to land after them for the borrow pass
  // and before them for the drop walk.
  [[gnu::always_inline]] void emit_move_marker(Val v,
                                               bool subsumes_parts = false) {
    if (!v.place || !v.address || is_copy(v.type)) {
      return;
    }
    emit_move_marker_slow(v, subsumes_parts);
  }
  [[gnu::always_inline]] void record_move_event(Val v) {
    if (!v.place || !v.address || is_copy(v.type)) {
      return;
    }
    record_move_event_slow(v, cur_span_);
  }
  // The same event, reported at the span of the construct that moved the
  // place rather than at the read that lowered last.
  void record_move_event(Val v, diag::Span span);
  void emit_move_marker_slow(Val v, bool subsumes_parts);
  void record_move_event_slow(Val v, diag::Span span);
  // Uses a value, emitting a Move marker when a non-Copy place is
  // consumed. The marker's source is the place address so later
  // ownership analysis observes origins, not temporaries.
  [[gnu::always_inline]] void mark_move(Val v) {
    emit_move_marker(v);
    record_move_event(v);
  }
  // A projection that takes a non-Copy value out of a field consumes the
  // field's place, so the enclosing owner's drop skips it.
  void mark_field_move(ast::ExprIdx expr);
  // Resolves a register to the local it names and the field path from
  // that local's root, when it names either.
  bool place_of_register(u32 reg, u32& local_out, std::vector<u32>& path) const;
  // The name of the type that declares the `drop` a value of `type` ends
  // with, or nothing when no `impl` block declares one for it.
  std::optional<std::string_view> custom_drop_name(ir::TypeIdx type) const;
  // Whether a pattern is taking apart a value whose type declares a
  // destructor, which the destructor's whole-value receiver forbids.
  // Answers true after reporting, the destructor's own body exempt.
  bool destructure_refused(ir::TypeIdx type,
                           ir::OperandIdx op,
                           diag::Span span);
  ir::TypeIdx type_at_path(ir::TypeIdx type, std::span<const u32> path);
  // Reading the value out is the read the move authorizes, so it has to
  // be emitted before the marker that moves the place.
  [[gnu::always_inline]] ir::OperandIdx use_value(Val v) {
    const ir::OperandIdx value = materialize(v).op;
    mark_move(v);
    return value;
  }
  // A cast of a reference reads the borrow instead of consuming it:
  // the reference answers for its place after the cast as before, and
  // the pointer the cast yields is outside the region system. An
  // owning value stays with whoever held it, so this is for reads of
  // references alone.
  [[gnu::always_inline]] ir::OperandIdx read_borrow(Val v) {
    return materialize(v).op;
  }
  // Whether a module's bodies lower whole. A module outside the staged
  // toolchain always does; a staged one does when its package is the
  // run's own - the member this run checks or builds, whose files
  // stage in place of the embedded copies, so the bodies this run
  // answers for are exactly the ones the lazy rule would hide. The
  // toolchain packages a program only reads stay lazy.
  bool lowers_whole(u32 m) const {
    if (!pkg.tree.modules[m]->is_staged) {
      return true;
    }
    const std::string_view path = pkg.tree.modules[m]->path;
    const usize sep = path.find("::");
    const std::string_view member =
        sep == std::string_view::npos ? path : path.substr(0, sep);
    return member == pkg.tree.package_name;
  }
  // The walk over the short table is a handful of compares and runs at
  // nearly every place name a body reads, so it stays in the caller's
  // frame; the keyed walk over the long table is out of line.
  [[gnu::always_inline]] const Local* lookup_local(
      std::string_view name) const {
    if (locals.size() > LOCAL_KEY_LIMIT) {
      return lookup_local_indexed(name);
    }
    for (usize i = locals.size(); i > 0; --i) {
      if (base::same_name(locals[i - 1].name, name)) {
        return &locals[i - 1];
      }
    }
    return nullptr;
  }
  const Local* lookup_local_indexed(std::string_view name) const;
  // The views of `locals`, settling the locals appended since they were
  // last asked for.
  const LocalIndex& local_index() const;
  // True when a value of `type` carries a borrow, either itself or in a
  // field of an aggregate.
  // The answer for a type never changes, and the questions a body asks
  // repeat, so the memo hit stays at the call and only the walk is out of
  // line.
  [[gnu::always_inline]] bool carries_borrow(ir::TypeIdx type) const {
    constexpr u8 BORROWS = 1;
    const usize index = type.idx;
    if (index < borrow_memo_.size()) {
      const u8 memo = borrow_memo_[index];
      if (memo != 0) {
        return memo == BORROWS;
      }
    }
    return carries_borrow_slow(type);
  }
  bool carries_borrow_slow(ir::TypeIdx type) const;
  bool carries_borrow_walk(ir::TypeIdx type) const;
  // Records what `&place` borrows, and what a read of `local` names, so
  // a reference reaches the extent rule even when a call, an aggregate,
  // or an alias stands between them.
  void record_borrow_of(ast::ExprIdx place);
  void record_alias(const Local& local);
  // Records what a place read takes a reference out of: `holder.p` and
  // `v[i]` name what the local they are rooted at names.
  void record_place_alias(ast::ExprIdx place);
  // True when a value of `type` borrows a local that outlives `place`:
  // storing it would leave the reference reading a slot whose block has
  // ended. `sources` are the locals the value's lowering borrowed from.
  bool escapes_referent(ir::TypeIdx type,
                        diag::Span span,
                        ast::ExprIdx place,
                        std::span<const u32> sources) const;
  // An argument of a call, with where its loans start in `borrow_sources`.
  struct KeptValue {
    ast::ExprIdx expr;
    ir::TypeIdx type;
    usize sources_from;
    // The callee and the parameter position the argument lands in: the
    // kept-value check reads the callee's disposition for it.
    ast::ItemIdx callee;
    u32 param_index;
    // The callee borrows this argument for the call instead of taking
    // ownership of it.
    bool borrowed_parameter;
  };
  // One place a call hands a view argument to a user function, held until
  // the callee's kept-parameter summary is known.
  struct KeptCheck {
    ast::ItemIdx callee;
    u32 param_index;
    ir::TypeIdx type;
    diag::Span span;
    // The destination local and the argument's loan sources, captured
    // where the check ran so the deferred pass needs no per-function
    // state.
    u32 target_index;
    std::vector<std::pair<u32, std::string>> sources;
  };
  // A call through which a parameter's view reaches a caller-owned place:
  // if the callee keeps its parameter, so does this function.
  struct KeptEdge {
    u32 callee_item;
    u32 callee_param;
    u32 caller_item;
    u32 caller_param;
  };
  // The function being lowered and which parameter each of its parameter
  // slots came from, so a call can tell that an argument names a
  // parameter of the body (kept disposition).
  ast::ItemIdx cur_item_ = ast::ItemIdx::invalid();
  std::unordered_map<u32, u32> param_of_local_;
  // The files of the staged prelude's modules: an item declared there is
  // the library's, whatever instantiation it was recorded under.
  std::unordered_set<u32> staged_files_;
  // Which parameters each function's body keeps, and the calls through
  // which one function's keep implies another's. The fixpoint over the
  // edges runs once every body has been lowered.
  std::unordered_map<u32, std::set<u32>> kept_params_;
  std::vector<KeptEdge> keep_edges_;
  // Call sites that handed a view to a user function: resolved once the
  // summaries settle.
  std::vector<KeptCheck> pending_kept_checks_;
  // The outer local each reference capture of a closure names, keyed by
  // the closure expression and its instantiation. A place is packed as
  // (frame depth, index); the closure body's keep check compares those,
  // not the capture list's order.
  std::unordered_map<u64, std::vector<u32>> closure_capture_outer_;
  // The frame depth a closure body lowers at: the enclosing frame's plus
  // one. A place of a deeper frame lives less long than one of a
  // shallower frame.
  std::unordered_map<u64, u32> closure_body_depth_;
  // The frame the function being lowered belongs to: 0 for a body, one
  // more for each closure it nests in.
  u32 frame_depth_ = 0;
  // The lowered item of each spec implementation's parametric body, by
  // spec index: a method reached through a generic impl carries no item
  // a summary could key on, so the body's own item answers for it.
  std::unordered_map<u32, std::vector<u32>> spec_body_items_;
  // Lowers one argument a call may keep, in the callee's parameter
  // type: the places it lends to the callee and the loans the value
  // carries are recorded for the kept-value check, which asks that the
  // value outlive them. `index` is the parameter the
  // declaration spells at `callee`, which decides whether the callee
  // borrows the argument for the call.
  Val lower_kept_argument(ast::ExprIdx expr,
                          ir::TypeIdx param,
                          ast::ItemIdx callee,
                          usize index,
                          std::vector<ast::ExprIdx>& borrowed_places,
                          std::vector<KeptValue>& kept);
  // Lowers every argument a call site spells into `ops`, in order: the
  // places the callee may write through are recorded, the values it may
  // keep are lowered and checked against them, and `skip`
  // names the compile-time positions that lower no value. `params`
  // pairs with `args`, and `receiver_place` is a receiver expression
  // the callee may write through, recorded like an argument. `callee`
  // is the item that declares the callee - invalid when the tree does
  // not declare one - and `first_param` is the declaration index
  // `args[0]` meets, the receiver's slot for a method. False when the
  // build failed or the lowering terminated.
  bool lower_call_arguments(std::span<const ast::ExprIdx> args,
                            std::span<const ir::TypeIdx> params,
                            std::span<const u32> skip,
                            std::optional<ast::ExprIdx> receiver_place,
                            std::vector<ir::OperandIdx>& ops,
                            ast::ItemIdx callee,
                            usize first_param);
  // Applies the extent rule to the values a call may keep: the callee
  // owns storage and can leave one there, so the value's loans have to
  // outlive the places `borrowed_places` names, which are the places
  // the call may write through. True when it refused.
  bool check_kept_values(const std::vector<KeptValue>& values,
                         const std::vector<ast::ExprIdx>& borrowed_places);
  // True when the place reaches a local of this frame that ends before
  // the place does: what the place kept a view of is a slot the block
  // that declares it ends. `first` is the first local the handing out
  // ends; parameters outlive every block of the frame.
  bool kept_view_escapes(ast::ExprIdx expr, diag::Span span, usize first);
  // Records on the places a call borrowed the locals the views it kept
  // name, so handing one of those places out of its block sees them
  void note_kept_referents(const std::vector<KeptValue>& values,
                           const std::vector<ast::ExprIdx>& borrowed_places);
  // Applies the extent rule to an argument a call may keep: the callee
  // owns storage and can leave the value there, so the value's loans
  // have to outlive the place the call borrows. `sources_from` is the
  // `borrow_sources` length before the argument was lowered.
  bool check_kept_extent(ir::TypeIdx type,
                         diag::Span span,
                         ast::ExprIdx place,
                         usize sources_from);
  // Gives the locals a binding added from `first` onward the locals its
  // value borrowed from. `sources_from` is the `borrow_sources` length
  // before the value was lowered.
  void note_referents(ir::TypeIdx type, usize first, usize sources_from);
  // The local a place expression is rooted at, or nullptr when it is not
  // rooted at one. `through_deref` decides whether a dereference is a
  // step of the path: the local an assignment names is the one this
  // function owns, so the storage behind a pointer is somebody else's.
  const Local* rooted_local(ast::ExprIdx place,
                            bool through_deref = true) const;
  const analyzer::CheckedModule::StaticInfo* lookup_static(
      u32 mod,
      std::string_view name) const;
  // The block-scoped uses of the block being lowered, innermost last:
  // the bindings the checker held, read the same way. A use statement
  // binds its names into the open frame, and a lookup probes the frames
  // before the module's own scope.
  std::vector<std::vector<analyzer::Import>> block_imports_;
  void bind_block_use(u32 module, ast::StmtIdx stmt);
  // A static or const read: the declared type wins, a literal or a
  // compile-time initializer splices, anything else is a diagnostic.
  Val lower_static_ref(const analyzer::CheckedModule::StaticInfo& info,
                       const ir::TypeIdx* expected,
                       diag::Span span);
  // Whether the function table has room for one more: a package past the
  // budget is a diagnostic the reader can act on rather than an internal
  // failure, and both reservation paths share the one number. `span` is
  // the declaration whose slot the budget could not hold.
  bool fn_budget_available(diag::Span span);
  [[gnu::always_inline]] ir::TypeIdx expr_type(ast::ExprIdx expr) {
    const analyzer::CheckedModule::ExprType* entry =
        pkg.modules[module].expr_type_of(expr, cur_inst_);
    if (entry == nullptr && cur_inst_ != analyzer::NO_INST) {
      // A body the checker checked at its definition site carries its
      // records under that key: a pinned inherent block's methods are
      // concrete code whose self type happens to be an instantiation,
      // and the lowering reads them the way the definition wrote them.
      entry = pkg.modules[module].expr_type_of(expr, analyzer::NO_INST);
    }
    return entry != nullptr ? entry->type : error_type();
  }
  const analyzer::CheckedModule::CallTarget* call_target(
      ast::ExprIdx callee) const;
  const analyzer::CheckedModule::CallTarget* display_target(
      ast::ExprIdx arg) const;
  const analyzer::CheckedModule::IndirectCall* indirect_call(
      ast::ExprIdx callee) const;
  const analyzer::CheckedModule::ClosureFn* closure_fn(ast::ExprIdx expr) const;
  const analyzer::CheckedModule::ClosureLit* closure_lit(
      ast::ExprIdx expr) const;
  std::vector<u32> comp_positions(ast::ItemIdx item) const;
  // True when the declaration at `item` writes the parameter at `index`
  // as a view or a reference, so the callee borrows the argument for the
  // call. A type parameter accepts a value into storage the callee owns,
  // so the type it instantiates to does not decide this.
  bool declares_borrow(ast::ItemIdx item, usize index, ir::TypeIdx param) const;
  // Whether the callee belongs to the staged prelude.
  bool item_is_staged(ast::ItemIdx item) const;
  // Whether the item's body keeps its parameter at `index`, unioned
  // over a spec declaration's implementations.
  bool item_keeps_parameter(u32 item_index, u32 index) const;
  // Whether the callee's body stores the parameter's view where it
  // outlives the call. Staged callees answer from their declaration; a
  // user callee from the fixed-point summary.
  bool keeps_parameter(ast::ItemIdx item, usize index, ir::TypeIdx param) const;
  // Finds the parameter of the body being lowered that `expr` names.
  bool parameter_of(ast::ExprIdx expr, u32& out) const;
  // Adds every parameter whose borrow `expr` carries, looking through
  // the aggregates it builds: a tuple or struct holding a parameter's
  // view hands the same loan over.
  void parameter_loans(ast::ExprIdx expr, std::vector<u32>& out);
  // Records the keep edges a call site implies.
  void record_keep_edges(const std::vector<KeptValue>& values,
                         const std::vector<ast::ExprIdx>& borrowed_places);
  // Resolves the deferred checks after every body has been lowered.
  void finish_kept_checks();
  void comp_key_into(std::string& key, const CompValue& value);
  // The identity of one specialization: the declaration, the type
  // arguments it clones under. It is written into `key` so a caller can
  // hand in storage it reuses, the way `fn_key` is.
  void specialization_key(ir::FunctionIdx source,
                          const std::vector<ir::TypeIdx>& args,
                          std::string& key);
  // The row a reservation names: the declaration, the instantiation,
  // the signature, and the comp argument values. A caller hands in the
  // storage for `key`, which every call site builds. Creating the row
  // here fixes every function's index at reservation time, so a clone
  // or synthesized body cannot take the index a later publish expects.
  void reserve_function_row(const FnEntry& entry,
                            std::span<const ir::TypeIdx> params);
  // Reserves a function whose meta is already final and whose body the
  // caller emits itself (`clone`, `display$`, `drop$`): the entry keeps
  // the two tables in step, and the row takes the index.
  ir::FunctionIdx reserve_body_function(ir::FunctionMeta meta);
  static void append_index(std::string& out, u32 value, char separator);
  void fn_key(std::string& key,
              ast::ItemIdx item,
              const std::vector<ir::TypeIdx>& params,
              ir::TypeIdx ret,
              u32 inst,
              std::span<const CompVal> comp_args,
              std::span<const ir::TypeIdx> extra_generics = {});
  // Whether a signature names an IR type parameter, or a nominal whose
  // member does. A true answer records a parametric callee at the call.
  bool signature_mentions_param(const std::vector<ir::TypeIdx>& params,
                                ir::TypeIdx ret,
                                ir::TypeIdx owner) const;
  // Reserves (or finds) the IR function for one instantiation. `kind`
  // says what the symbol names, because a method and an associated
  // function share an item. `extra_generics` are the method's own type
  // arguments, appended to the symbol's generics.
  ir::FunctionIdx fn_index(u32 mod,
                           ast::ItemIdx item,
                           std::string_view name,
                           const std::vector<ir::TypeIdx>& params,
                           ir::TypeIdx ret,
                           u32 inst,
                           std::vector<CompVal> comp_args,
                           ir::SymbolKind kind = ir::SymbolKind::Free,
                           std::span<const ir::TypeIdx> extra_generics = {},
                           ir::TypeIdx owner = ir::TypeIdx(base::INVALID_IDX),
                           bool parametric = false);
  u32 callee_inst(const analyzer::CheckedModule::CallTarget* target) const;
  // The `Func` type a parametric call's callee operand carries: the
  // signature the definition-site check resolved, its parameters
  // materialized consecutively so the range holds.
  ir::TypeIdx func_signature(const std::vector<ir::TypeIdx>& params,
                             ir::TypeIdx ret);
  // The row a call the parametric form cannot name carries: a
  // generic item's parametric function, or a bound's spec
  // and method. `args` are the type arguments the call resolved.
  ir::ParametricCalleeIdx parametric_callee_record(
      ir::ParametricCalleeKind kind,
      ir::FunctionIdx function,
      str::StringPoolId spec,
      str::StringPoolId method,
      const std::vector<ir::TypeIdx>& args);
  // The record for a call to a generic item, found by the item its
  // once-checked body belongs to. Invalid when the item has none.
  ir::ParametricCalleeIdx generic_callee(ast::ItemIdx item,
                                         const std::vector<ir::TypeIdx>& args,
                                         diag::Span span);
  // Ends a parametric call: the callee operand is the record, and the
  // value operands follow it.
  Val emit_parametric_call(const std::vector<ir::OperandIdx>& ops,
                           const std::vector<ir::TypeIdx>& params,
                           ir::TypeIdx ret,
                           ir::ParametricCalleeIdx callee,
                           diag::Span span);

  // --- Specialization  ---
  //
  // The pass replaces every parametric callee a body carries with the
  // function its arguments decide, cloning the definition-site body
  // once per (item, arguments) pair. It runs after every body lowered
  // and before the storage is built, so the borrow pass and the
  // backends meet monomorphic code only.
  //
  // One clone in flight: the source register and block of every part,
  // and the substitution its types take.
  struct CloneState {
    const std::vector<ir::TypeIdx>* args = nullptr;
    std::unordered_map<u32, ir::RegisterIdx> registers;
    std::unordered_map<u32, ir::BlockIdx> blocks;
    // The substitution each source type resolved to under `args`: an
    // operand names the types its siblings name, so one clone asks the
    // same question several times.
    std::unordered_map<u32, ir::TypeIdx> substitutions;
    // The call that instantiates the clone. A carried body's
    // instructions have no spans of their own, so a diagnostic from the
    // clone names the dependent's call instead.
    diag::Span instantiation_span;
    // The row in specialization_traces_ the clone's instructions
    // point at.
    u32 trace_id = LoweredPackage::NO_SPECIALIZATION_TRACE;
  };
  // One instruction of a clone, staged until its operands can be
  // appended as a single contiguous run.
  struct StagedInstruction {
    ir::Opcode op = ir::Opcode::Noop;
    ir::InstructionFlags flags;
    ir::RegisterIdx dst = ir::RegisterIdx::invalid();
    ir::TypeIdx measure = ir::TypeIdx::invalid();
    diag::Span span;
    std::vector<ir::Operand> operands;
  };
  void specialize();
  // Clones one definition-site body under `args`. `trace_id` names the
  // instantiation path the clone's instructions record.
  void clone_body(ir::FunctionIdx source,
                  ir::FunctionIdx clone,
                  const std::vector<ir::TypeIdx>& args,
                  diag::Span instantiation_span,
                  u32 trace_id);
  void translate_instruction(ir::InstructionIdx source,
                             CloneState& state,
                             std::vector<StagedInstruction>& out);
  // Resolves an end whose destructor the substitution decided: the
  // concrete end's markers, load, and glue call, or nothing. `place` is
  // the translated operand and `dropped` the type it ends.
  void resolve_parametric_drop(const ir::Operand& place,
                               ir::TypeIdx dropped,
                               bool end_moved,
                               CloneState& state,
                               diag::Span span,
                               std::vector<StagedInstruction>& out);
  ir::RegisterIdx clone_register(ir::RegisterIdx source,
                                 ir::TypeIdx type,
                                 CloneState& state);
  // The function a generic item's body specializes to for `args`, cloned
  // on first need and memoized by (body, arguments).
  ir::FunctionIdx specialize_body(ir::FunctionIdx source,
                                  const std::vector<ir::TypeIdx>& args,
                                  diag::Span instantiation_span);
  // The function a summary module's carried body names after its
  // storage merged into this build.
  ir::FunctionIdx merge_summary_function(u32 module, ir::FunctionIdx function);
  ir::FunctionIdx specialize_generic(ast::ItemIdx item,
                                     const std::vector<ir::TypeIdx>& args,
                                     diag::Span span);
  // A type under a specialization's substitution: a `Param` becomes the
  // argument it names, and a composite rebuilds from its parts.
  ir::TypeIdx substitute_type(ir::TypeIdx type,
                              const std::vector<ir::TypeIdx>& args);
  ir::TypeIdx substitute_type_memoed(ir::TypeIdx type, CloneState& state);
  // The minted instance of a nominal declaration with `args`, or an
  // invalid type when none exists.
  ir::TypeIdx nominal_instance(ast::ItemIdx item,
                               const std::vector<ir::TypeIdx>& args);
  // Mints the concrete instance of a nominal declaration when no
  // equivalent was minted before: its shape is the generic one under
  // the same substitution.
  ir::TypeIdx mint_nominal(ir::TypeIdx generic_type,
                           ast::ItemIdx item,
                           const std::vector<ir::TypeIdx>& args);
  // The type a storage copy stands for: follows the origin chain to
  // its end, so a copy of a copy resolves past both.
  ir::TypeIdx canonical_type(ir::TypeIdx type) const;
  // Whether two types are the same declaration under copies: equal
  // indexes, or equal once copies and composite parts resolve.
  bool type_equivalent(ir::TypeIdx a, ir::TypeIdx b) const;
  // The implementation a dispatch record names.
  ir::FunctionIdx resolve_dispatch(str::StringPoolId spec,
                                   str::StringPoolId method,
                                   ir::TypeIdx receiver,
                                   diag::Span span);
  // The function an implementation's method lowers to: a further
  // specialization when the impl is generic, its instantiation otherwise.
  ir::FunctionIdx method_function(
      u32 module,
      const analyzer::CheckedModule::MethodInfo& info,
      diag::Span span);
  // The function one callee record resolves to. `subst` is the
  // substitution of the body the record sits in, or null for a concrete
  // body; the record's own arguments are substituted under it.
  ir::FunctionIdx resolve_callee(ir::ParametricCalleeIdx callee,
                                 const std::vector<ir::TypeIdx>* subst,
                                 diag::Span span);
  // Rewrites a concrete body's call whose callee is a record.
  void resolve_record_call(ir::InstructionIdx instr);
  // Type arguments of a nominal type, empty for a plain declaration.
  std::vector<ir::TypeIdx> nominal_arguments(ir::TypeIdx type) const;
  // The type arguments a generic receiver's declaration takes: a
  // nominal's parameters, or a slice's element (an `impl<T> [T]`).
  std::vector<ir::TypeIdx> receiver_type_args(ir::TypeIdx type) const;
  // Type arguments a generic free function or intrinsic bound.
  std::vector<ir::TypeIdx> fn_args_for(ast::ItemIdx item, u32 inst) const;
  u32 generic_inst_index(ir::TypeIdx type) const;
  const analyzer::CheckedModule::StructInfo* struct_info(
      ir::TypeIdx type) const;
  // Follows a field storage copy back to the type it was copied from.
  [[gnu::always_inline]] ir::TypeIdx type_origin(ir::TypeIdx type) const {
    return type.idx < type_origins_.size() &&
                   type_origins_[type.idx] != base::INVALID_IDX
               ? ir::TypeIdx(type_origins_[type.idx])
               : type;
  }
  ir::TypeIdx storage_copy(ir::TypeIdx type);
  ir::TypeTag literal_tag(ast::LiteralIdx value, const ir::TypeIdx* expected);
  // Interns a name: the bytes are NFC-normalized, so canonically equivalent
  // spellings are one name. Source names and anything derived from them go
  // through these; literal bytes and diagnostics keep the raw paths.
  // `intern_copied` copies the (normalized) bytes into the table when they
  // do not outlive the call. Either reports the shared table as spent once
  // and marks the run failed; a caller that gets an invalid id stops.
  str::StringPoolId intern_name(std::string_view name);
  str::StringPoolId intern_name_copied(std::string_view name);
  // The byte-exact intern for string literal contents and other bytes
  // that are not names; the bytes are never normalized.
  str::StringPoolId intern(std::string_view bytes);
  str::StringPoolId intern_copied(std::string_view bytes);
  // The report and the failure both paths share.
  str::StringPoolId intern_result(const std::optional<str::StringPoolId>& id);
  // The one report a spent name table gets, which the gather path reaches
  // without an interning call of its own.
  str::StringPoolId report_name_table_exhausted();
  Val lower_literal(ast::LiteralIdx lit_idx,
                    const ir::TypeIdx* expected,
                    bool negate = false);
  ir::OperandIdx imm_from_u64(ir::TypeTag tag, ir::TypeIdx type, u64 value);
  Val place_addr(ast::ExprIdx expr);
  bool is_rooted_place(ast::ExprIdx expr) const;
  bool unsafe_call_result(ast::ExprIdx expr) const;
  Val checked_index_addr(Val base, Val position, diag::Span span);
  // Whether a checked type is a `Range<T>` value. The interval types
  // are reserved to core, so the shape is the declaration's.
  bool is_range_type(ir::TypeIdx type);
  // The half-open `[start, width)` a range value names over a run of
  // `len` elements. Both endpoints and their order are checked at
  // runtime; `start` and `width` are `usize` operands.
  struct RunBounds {
    ir::OperandIdx start = ir::OperandIdx::invalid();
    ir::OperandIdx width = ir::OperandIdx::invalid();
  };
  bool run_bounds(Val range,
                  ir::OperandIdx len,
                  RunBounds& out,
                  diag::Span span);
  // Writes one endpoint of a range expression into `range_slot`:
  // `Included` for a start and for an end after `..=`, `Excluded` for
  // the other ends, and `Unbounded` for an absent side.
  bool store_bound(ast::ExprIdx expr,
                   Val range_slot,
                   std::string_view field,
                   ast::ExprIdx endpoint,
                   bool included);
  Val lower_range(ast::ExprIdx expr);
  // A run of `base` as a view: a fixed array is borrowed for it, a
  // slice re-slices to its own kind, and a `str` to `str`. `exclusive`
  // selects `&mut [T]` when the receiver is an array.
  Val lower_subslice(Val base, Val range, bool exclusive, diag::Span span);
  // A `usize` immediate, sized for the target.
  ir::OperandIdx const_usize(u64 value);
  // An integer immediate of any width, encoded for `type`.
  ir::OperandIdx int_operand(u64 value, ir::TypeIdx type);
  ir::OperandIdx index_operand(u32 index);
  bool struct_field_index(ir::TypeIdx type,
                          std::string_view name,
                          u32& index_out);
  // The position of `name` in the names of the type `key` names, by a name
  // order built once per type: for a list long enough that walking it costs
  // more, as a structure of a thousand fields cost every read of one of them
  // the whole list.
  bool name_index_of(u32 key,
                     std::span<const std::string_view> names,
                     std::string_view name,
                     u32& index_out);
  const std::vector<u32>& name_order(u32 key,
                                     std::span<const std::string_view> names);
  ir::TypeIdx field_type_of(ir::TypeIdx base, u32 index, diag::Span span);
  void bind_pattern(ast::PatternIdx pattern, Val init);
  Val lower_path(ast::ExprIdx expr, const ir::TypeIdx* expected);
  // A closure literal or coercion as a value: the code with its
  // environment, packed as the function type lays out.
  Val lower_closure(ast::ExprIdx expr);
  // Reserves (or finds) the function a closure body compiles to.
  // The environment arrives first, then the closure's parameters;
  // plain functions coerce through a wrapper that drops it. `env`
  // is the environment tuple's reference type, invalid when the
  // closure captures nothing.
  ir::FunctionIdx closure_fn_index(u32 mod,
                                   ast::ExprIdx key,
                                   const std::vector<ir::TypeIdx>& params,
                                   ir::TypeIdx ret,
                                   u32 inst,
                                   ir::TypeIdx env);
  // The environment type of a capture list: a structural tuple with
  // one field per capture, a reference or the copied value itself.
  // The creation site and the synthetic function build it the same
  // way, so structural interning gives them one type.
  ir::TypeIdx closure_env_type(
      const std::vector<analyzer::CheckedModule::ClosureLit::Capture>&
          captures);
  // The literal a closure nominal names, resolved once per type: what
  // its values coerce to and what code they call.
  const ClosureEntry* closure_entry(ir::TypeIdx type);
  // The view of a closure value: the code the literal registered and a
  // pointer to the environment the value owns.
  Val closure_view(Val value);
  // A call through a function value: the callee operand carries the
  // value, and the signature comes from its function type.
  Val lower_indirect_call(ast::ExprIdx expr);
  void lower_closure_fn(const FnEntry& entry);
  // The function a builtin's `Display` dispatch answers with: the
  // inline expansion, emitted once per type with the spec method's own
  // signature.
  ir::FunctionIdx display_fn_for(ir::TypeIdx type);
  void lower_display_fn(ir::FunctionIdx fn,
                        ir::TypeIdx type,
                        ir::TypeIdx self_ty,
                        ir::TypeIdx view_ty);
  // The function that ends a value of the type: the drop pass's walk,
  // emitted once per type, which a specialization's end calls (the
  // clone's blocks are fixed before its body is translated).
  ir::FunctionIdx drop_fn_for(ir::TypeIdx type);
  void lower_drop_fn(ir::FunctionIdx fn, ir::TypeIdx type);
  // Publishes the body a synthesized function just emitted: the
  // reserved blocks in order, the entry one carrying the parameters.
  void publish_body(ir::FunctionIdx fn);
  ir::ExternalFunctionIdx declare_external(
      std::string_view name,
      ir::TypeIdx ret,
      const std::vector<ir::TypeIdx>& params);
  const analyzer::CheckedModule::VariantUse* variant_use(
      ast::PathIdx path) const;
  const analyzer::CheckedModule::VariantUse* variant_use_in(ast::PathIdx path,
                                                            u32 inst) const;
  // The constant a value-parameter use splices, by the expression and
  // the instantiation the body was lowered under.
  const analyzer::CheckedModule::ValueSplice* value_splice(
      ast::ExprIdx expr) const;
  const analyzer::CheckedModule::ValueSplice* value_splice_in(ast::ExprIdx expr,
                                                              u32 inst) const;
  const analyzer::CheckedModule::EnumInfo* enum_info(ir::TypeIdx type) const;
  bool variant_index(ir::TypeIdx enum_type,
                     std::string_view name,
                     u32& index_out);
  std::vector<ir::TypeIdx> variant_payload(ir::TypeIdx enum_type, u32 variant);
  Val lower_variant_construct(ast::ExprIdx expr,
                              const analyzer::CheckedModule::VariantUse* use);
  ir::OperandIdx disc_operand(u32 discriminant);
  Val lower_call(ast::ExprIdx expr);
  Val lower_associated_call(ast::ExprIdx expr);
  Val lower_intrinsic_call(ast::ExprIdx expr,
                           const analyzer::CheckedModule::FnSig& sig,
                           const std::vector<ir::TypeIdx>& type_args);
  Val lower_sys_write_intrinsic(ast::ExprIdx expr,
                                const analyzer::CheckedModule::FnSig& sig,
                                const std::vector<ir::TypeIdx>& type_args);
  Val lower_sys_read_intrinsic(ast::ExprIdx expr,
                               const analyzer::CheckedModule::FnSig& sig,
                               const std::vector<ir::TypeIdx>& type_args);
  Val lower_memcopy_bytes_intrinsic(ast::ExprIdx expr,
                                    const analyzer::CheckedModule::FnSig& sig,
                                    const std::vector<ir::TypeIdx>& type_args);
  Val lower_memset_intrinsic(ast::ExprIdx expr,
                             const analyzer::CheckedModule::FnSig& sig,
                             const std::vector<ir::TypeIdx>& type_args);
  Val lower_drop_in_place_intrinsic(ast::ExprIdx expr,
                                    const analyzer::CheckedModule::FnSig& sig,
                                    const std::vector<ir::TypeIdx>& type_args);
  Val lower_slice_at_intrinsic(ast::ExprIdx expr,
                               const analyzer::CheckedModule::FnSig& sig,
                               const std::vector<ir::TypeIdx>& type_args);
  Val lower_slice_at_mut_intrinsic(ast::ExprIdx expr,
                                   const analyzer::CheckedModule::FnSig& sig,
                                   const std::vector<ir::TypeIdx>& type_args);
  Val lower_read_intrinsic(ast::ExprIdx expr,
                           const analyzer::CheckedModule::FnSig& sig,
                           const std::vector<ir::TypeIdx>& type_args);
  Val lower_environ_intrinsic(ast::ExprIdx expr,
                              const analyzer::CheckedModule::FnSig& sig,
                              const std::vector<ir::TypeIdx>& type_args);
  Val lower_runtime_access_intrinsic(ast::ExprIdx expr,
                                     const analyzer::CheckedModule::FnSig& sig,
                                     std::string_view name);
  Val lower_elem_ptr_intrinsic(ast::ExprIdx expr,
                               const analyzer::CheckedModule::FnSig& sig,
                               const std::vector<ir::TypeIdx>& type_args);
  Val lower_uninit_intrinsic(ast::ExprIdx expr,
                             const analyzer::CheckedModule::FnSig& sig,
                             const std::vector<ir::TypeIdx>& type_args);
  Val lower_size_of_intrinsic(ast::ExprIdx expr,
                              const analyzer::CheckedModule::FnSig& sig,
                              const std::vector<ir::TypeIdx>& type_args);
  Val lower_wrapping_intrinsic(ast::ExprIdx expr,
                               const analyzer::CheckedModule::FnSig& sig,
                               const std::vector<ir::TypeIdx>& type_args);
  Val lower_alloc_intrinsic(ast::ExprIdx expr,
                            const analyzer::CheckedModule::FnSig& sig,
                            const std::vector<ir::TypeIdx>& type_args);
  Val lower_swap_intrinsic(ast::ExprIdx expr,
                           const analyzer::CheckedModule::FnSig& sig,
                           const std::vector<ir::TypeIdx>& type_args);
  Val lower_alloc_bytes_intrinsic(ast::ExprIdx expr,
                                  const analyzer::CheckedModule::FnSig& sig);
  Val lower_slice_ptr_intrinsic(ast::ExprIdx expr,
                                const analyzer::CheckedModule::FnSig& sig,
                                const std::vector<ir::TypeIdx>& type_args);
  Val lower_slice_len_intrinsic(ast::ExprIdx expr,
                                const analyzer::CheckedModule::FnSig& sig,
                                const std::vector<ir::TypeIdx>& type_args);
  Val lower_str_bytes_intrinsic(ast::ExprIdx expr,
                                const analyzer::CheckedModule::FnSig& sig,
                                const std::vector<ir::TypeIdx>& type_args);
  Val lower_slice_from_parts_intrinsic(
      ast::ExprIdx expr,
      const analyzer::CheckedModule::FnSig& sig,
      const std::vector<ir::TypeIdx>& type_args);
  Val lower_str_from_parts_intrinsic(ast::ExprIdx expr,
                                     const analyzer::CheckedModule::FnSig& sig,
                                     const std::vector<ir::TypeIdx>& type_args);
  Val lower_scalar_from_parts_intrinsic(
      ast::ExprIdx expr,
      const analyzer::CheckedModule::FnSig& sig,
      const std::vector<ir::TypeIdx>& type_args);
  Val lower_debug_assert_intrinsic(ast::ExprIdx expr,
                                   const analyzer::CheckedModule::FnSig& sig);
  Val lower_trap_intrinsic(ast::ExprIdx expr);
  Val lower_position_intrinsic(ast::ExprIdx expr, std::string_view name);
  // The summary module that declares the item, or nothing when none: a
  // generic instantiation records its signature in the calling module,
  // so the item's own module is what says a summary carries its body
  std::optional<u32> summary_module_of(ast::ItemIdx item) const;
  // Item -> summary module, built over the summary modules' items and
  // their impl methods on the first question. The tree is fixed once
  // checking finished, so the index holds for the run.
  mutable std::unordered_map<u32, u32> summary_module_index_;
  mutable bool summary_module_indexed_ = false;
  // A call into a package a summary answers for: its code lives in the
  // dependency's own artifact, so the call names the symbol the
  // dependency's build wrote for it. A method's receiver is
  // its first parameter and travels apart from the call's arguments.
  Val lower_summary_call(ast::ExprIdx expr,
                         std::string_view name,
                         std::span<const ir::TypeIdx> params,
                         ir::TypeIdx ret,
                         ast::ItemIdx item,
                         u32 module,
                         std::span<const ast::ExprIdx> args,
                         std::optional<Val> receiver,
                         const std::vector<ir::TypeIdx>& type_args);
  // A call to a generic body a summary carries: the callee is the
  // definition-site body merged into this build, and the call records
  // it for the specialization pass.
  Val lower_carried_call(ast::ExprIdx expr,
                         std::span<const ir::TypeIdx> params,
                         ir::TypeIdx ret,
                         u32 module,
                         std::span<const ast::ExprIdx> args,
                         std::optional<Val> receiver,
                         const std::vector<ir::TypeIdx>& type_args,
                         const analyzer::SummarySymbol& entry);
  // An `extern "C"` call: the declaration names the symbol, arguments
  // pass by value, and the opt-in was checked at the call site.
  Val lower_extern_call(ast::ExprIdx expr,
                        const analyzer::CheckedModule::FnSig& sig);
  // Merges a summary dependency's storage into this build, once per
  // module and before any body is lowered, so every index the build
  // hands out follows the merged tables.
  void merge_summary_module(u32 module);
  ir::TypeIdx usize_type();
  bool str_parts(Val str, ir::OperandIdx& bytes_out, ir::OperandIdx& len_out);
  bool slice_parts(Val slice,
                   ir::OperandIdx& bytes_out,
                   ir::OperandIdx& len_out);
  Val build_slice_value(ir::OperandIdx base,
                        ir::OperandIdx len,
                        ir::TypeIdx ref_ty,
                        diag::Span span);
  bool is_slice_ref(ir::TypeIdx param) const;
  ir::TypeIdx slice_pointee(ir::TypeIdx type) const;
  ir::OperandIdx advance_ptr(ir::OperandIdx ptr,
                             ir::OperandIdx offset,
                             diag::Span span);
  // Allocates `count` elements of `elem` on the heap and labels the raw
  // pointer with `ref_ty`, the `&mut` the caller owns. This is what
  // `alloc<T>` lowers to, factored out for callers that need a heap
  // buffer without going through the intrinsic.
  ir::RegisterIdx emit_heap_alloc(ir::TypeIdx elem,
                                  ir::TypeIdx ref_ty,
                                  ir::OperandIdx count,
                                  diag::Span span);
  Val lower_str_intrinsic(ast::ExprIdx expr, std::string_view name);
  Val lower_panic(ast::ExprIdx expr);
  // Lowers an expression whose value moves into a new owner. A rooted
  // field projection is handed over as a place, so the drop walk
  // records the partial move; a plain load would copy the field, and
  // the owner that still ends it would free the same buffer twice.
  Val lower_moved(ast::ExprIdx expr, const ir::TypeIdx* expected);
  // Whether `expr` names storage under an array's element, directly or
  // through a field of one.
  bool reads_through_array_element(ast::ExprIdx expr);
  ir::OperandIdx arg_for(Val arg, ir::TypeIdx param);
  Val load_disc(Val place);
  bool is_unit_payload(const std::vector<ir::TypeIdx>& payloads);
  Val void_value();
  Val load_payload_field(Val place,
                         ir::TypeIdx enum_type,
                         u32 variant,
                         u32 field);
  // The address of payload field `field` of variant `variant` at the
  // enum place: the representation is the backend's (
  // niches included), so the lowering only names the field.
  ir::RegisterIdx enum_field_addr(Val place,
                                  ir::TypeIdx enum_type,
                                  u32 variant,
                                  u32 field);
  // The same address cast to the field's own pointer, so a nested
  // pattern can project into it (a variant reads its discriminant).
  ir::RegisterIdx enum_field_ref_addr(Val place,
                                      ir::TypeIdx enum_type,
                                      u32 variant,
                                      u32 field);
  ir::TypeIdxRange variant_fields(ir::TypeIdx enum_type, u32 variant);
  void emit_br(ir::BlockIdx target);
  void emit_cond_br(ir::OperandIdx cond,
                    ir::BlockIdx then_block,
                    ir::BlockIdx else_block);
  ir::OperandIdx bool_operand(bool value);
  // Ends the program through the runtime panic, naming the site `span`
  // points at. `message` is a fat `str` operand.
  void emit_panic(diag::Span span, ir::OperandIdx message);
  // The same for a message whose bytes and length are already registers,
  // which is what a computed `panic(msg)` argument is.
  void emit_panic_registers(diag::Span span,
                            ir::RegisterIdx bytes,
                            ir::RegisterIdx len);
  // The `<file>:<line>:<column>` `span` names, interned. Empty when the
  // lowerer was handed no sources or the span names no file.
  ir::OperandIdx where_operand(diag::Span span);
  // The site the last spelling asked about. A body lowers in source order,
  // so the next question about the same file usually lies past this one and
  // the line count continues instead of restarting at the file's first byte.
  diag::LineCursor where_scan_;
  ir::OperandIdx str_operand(std::string_view message);
  Val lower_method_call(ast::ExprIdx expr);
  // `a[i]` where the checker resolved an `Index`/`IndexMut` impl: the
  // recorded call becomes a method call whose result reference is the
  // place of the element. `as_place` keeps that place; otherwise the
  // element is loaded.
  Val lower_spec_index(ast::ExprIdx expr,
                       const analyzer::CheckedModule::CallTarget* target,
                       bool as_place);
  // `a op b` where the checker resolved an operator spec's impl: the
  // recorded call takes its operands the way the method declares them,
  // and `!=` negates its result.
  Val lower_spec_binary(ast::ExprIdx expr,
                        const analyzer::CheckedModule::CallTarget* target);
  // `-a` where the checker resolved the `Neg` impl.
  Val lower_spec_unary(ast::ExprIdx expr,
                       const analyzer::CheckedModule::CallTarget* target);
  // `a < b` and its siblings where the checker resolved the
  // `PartialOrd` impl: the call returns `Option<Ordering>` and the
  // operator folds it into a bool.
  Val lower_spec_ordering(ast::ExprIdx expr,
                          const analyzer::CheckedModule::CallTarget* target,
                          ast::BinaryOp op);
  // Calls the operator method a recorded target names with the
  // receiver and (when the method takes one) the argument already
  // lowered.
  Val emit_spec_call(const analyzer::CheckedModule::CallTarget* target,
                     diag::Span span,
                     Val receiver,
                     Val argument,
                     bool has_argument);
  Val field_addr(Val base, std::string_view name, diag::Span span);
  Val lower_struct(ast::ExprIdx expr);
  Val lower_tuple(ast::ExprIdx expr);
  Val lower_array(ast::ExprIdx expr);
  std::optional<ir::OperandIdx> repeat_fill_byte(Val value,
                                                 ir::TypeIdx element);
  ir::Opcode int_binop(ast::BinaryOp op, ir::TypeTag tag);
  // `a / b` and `a % b` with the defined semantics: a zero divisor
  // panics, and a signed divisor of -1 wraps.
  Val lower_int_division(diag::Span span,
                         ast::BinaryOp op,
                         Val lhs,
                         Val rhs,
                         ir::TypeTag tag);
  // `a ** b` by repeated squaring: a logarithmic number of
  // multiplications answers any exponent, each one carrying the source
  // `*` policy. A negative exponent has no integer answer
  // and panics the way a zero divisor does.
  Val lower_int_power(diag::Span span, Val lhs, Val rhs, ir::TypeTag tag);
  // The backend form of `lhs op rhs` at `tag`: the four rational
  // operators on a float, and on an integer the masked shift count, the
  // divided-by-zero guard, and the power expansion. The binary
  // expression and the compound assignment differ only in where their
  // two operands come from.
  Val lower_scalar_binary(diag::Span span,
                          ast::BinaryOp op,
                          Val lhs,
                          Val rhs,
                          ir::TypeTag tag);
  Val lower_binary(ast::ExprIdx expr);
  // The element-wise equality of two aggregates the checker admitted to
  // == or !=, walking tuples and arrays and comparing leaves directly.
  Val emit_element_eq(Val lhs, Val rhs, diag::Span span);
  void store_result(Val slot, Val value);
  Val result_slot(ir::TypeIdx type, diag::Span span);
  void lower_arm_test(ast::PatternIdx pattern,
                      Val scrut_addr,
                      ir::TypeIdx scrut_type,
                      ir::BlockIdx body_block,
                      ir::BlockIdx fail_block);
  // Tests a run of sub-patterns against their places in order,
  // branching to `body` when all match and to `fail` on the first
  // failure. Each test runs in its own block; the caller reaches this
  // in a block whose places the GEPs already computed.
  void lower_arm_sequence(const std::span<const ast::PatternIdx>& patterns,
                          const std::vector<Val>& places,
                          ir::BlockIdx body,
                          ir::BlockIdx fail);
  // A pattern that binds takes a value out of its place, so it waits
  // until every test of its arm has passed: a pattern that fails leaves
  // the scrutinee whole for its owners to end. The tests queue their
  // bindings here, and the arm emits them where only a full match
  // reaches.
  struct QueuedBinding {
    ast::PatternIdx pattern;
    // The place the binding reads, or the place an in-place end covers.
    Val place;
    // Bind a shared reference to the place instead of moving its value.
    bool borrowed = false;
    // End the place instead of binding it: a payload an arm discards
    // with a wildcard ends once the arm commits.
    bool drop_here = false;
    // The block an end lands in: the one the arm's body starts in. Only
    // an end names a block, since a binding is emitted where the tests
    // arrive.
    ir::BlockIdx landing{base::INVALID_IDX};
    diag::Span span{};
  };
  void queue_binding(ast::PatternIdx pattern, Val place, bool borrowed);
  // Queues an end for `place`, whose code lands at the head of
  // `landing`. The queue is what decides where an end goes, so a
  // pattern tested on a path a guard can leave names the body.
  void queue_drop(Val place, diag::Span span, ir::BlockIdx landing);
  // Emits the queued bindings into the current block, which the tests
  // reach only once the whole pattern matched. An end goes to the block
  // its entry names, which the arm reaches only once it commits.
  void flush_queued_bindings();
  std::vector<QueuedBinding> queued_bindings_;
  // Whether `bind_pattern` alone can place a pattern: an irrefutable
  // binding, a wildcard, or a destructuring of those. A refutable
  // sub-pattern needs a test, not a binding.
  bool pattern_bindable(ast::PatternIdx pattern) const;
  // Whether a match scrutinee reads through a reference: its payload
  // stays the owner to end, and a wildcard must not touch it.
  bool scrutinee_borrowed(ast::ExprIdx expr) const;
  bool arm_borrowed_ = false;
  // The in-place ends a guarded arm's pattern deferred: a discard under
  // a guard waits for the arm's commit, so a false guard leaves the
  // value whole for the next arm to take.
  std::vector<Val> guarded_discards_;
  // Whether the arm being tested carries a guard: a by-value binding of
  // a non-`Copy` value would be taken before the guard runs, and a
  // false guard falls through with it gone.
  bool guard_arm_ = false;
  void expand_or_arms(
      const ast::ExprMatchArm& arm,
      std::vector<std::pair<ast::PatternIdx, ast::ExprIdx>>& out);
  // Alternatives to test for a condition pattern; a plain pattern is
  // its own only alternative.
  std::vector<ast::PatternIdx> condition_alternatives(ast::PatternIdx pattern);
  // Tests a condition pattern, taking the body on any match and the
  // failure path only when every alternative misses.
  void lower_condition_test(ast::PatternIdx pattern,
                            Val scrut_addr,
                            ir::TypeIdx scrut_type,
                            ir::BlockIdx body_block,
                            ir::BlockIdx fail_block);
  Val lower_match(ast::ExprIdx expr, const ir::TypeIdx* expected);
  Val lower_if(ast::ExprIdx expr, const ir::TypeIdx* expected);
  Val lower_loop(ast::ExprIdx expr);
  // Unrolls a `comp for` into one lowered body per comp-known element.
  Val lower_comp_for(ast::BlockIdx block,
                     ast::ExprIdx loop_expr,
                     const ir::TypeIdx* expected);
  Val lower_while(ast::ExprIdx expr);
  Val lower_question(ast::ExprIdx expr);

  // Compile-time evaluation: the evaluator lives in the analyzer, and
  // the lowerer keeps the entry points, the persistent comp bindings
  // the evaluator reads through, and the reporting back into its own
  // diagnostic stage.
  using CompFlow = comp::CompFlow;
  // The comp evaluation: what the checker marked `comp`, evaluated while
  // lowering. It reads the owner's state - the evaluator, the current
  // instantiation, the persistent comp bindings - so it is a
  // collaborator inside the class rather than a second owner, and the
  // surface the rest of the lowering names is these four methods.
  class Comp {
   public:
    explicit Comp(Lowerer& owner) : owner_(owner) {}

    // Top-level comp evaluation: the evaluator gets the current
    // instantiation as its seed and the persistent comp bindings as the
    // outer scope; a failure is reported where the lowering reports.
    bool evaluate(u32 mod, ast::ExprIdx expr, CompVal& out);
    // One const item's initializer, evaluated at a use site: item scope,
    // so no comp binding of the caller is visible.
    bool evaluate_item(u32 mod, ast::ExprIdx init, CompVal& out);
    // Binds one evaluated comp value to a pattern while the lowering
    // publishes comp arguments and declarations.
    bool bind_pattern(u32 mod,
                      ast::PatternIdx pattern,
                      const CompVal& value,
                      CompScope& scope,
                      diag::Span span);
    // The value a comp result becomes: an immediate, a string constant,
    // or a whole tuple built field by field.
    Val materialize(const CompVal& value, diag::Span span);

   private:
    // Reports the evaluator's last failure through the lowering's own
    // diagnostics.
    void report_failure();
    void report_failure(const analyzer::CompEval::EvalFailure& err);

    Lowerer& owner_;
  };
  Comp comp_lowering_{*this};
  // The format and `io` expansion: `fmt`'s format strings and the
  // `io::print` family, expanded into the copy sequences
  // describes. The second collaborator, built the way Comp is.
  class Fmt {
   public:
    explicit Fmt(Lowerer& owner) : owner_(owner) {}

    // The inline expansion for one value of a formattable type, as a
    // function's whole body: the receiver's reference and the
    // destination view are the function's parameters, and the total the
    // expansion would take is the answer.
    bool emit_scalar_display(diag::Span span,
                             ir::TypeIdx type,
                             ir::RegisterIdx value_ref,
                             ir::RegisterIdx view,
                             ir::TypeIdx view_ty,
                             ir::RegisterIdx& total);

   private:
    // The running state of one expansion: where the pieces write, what
    // bounds them, and the tuple they read their arguments from. The
    // caller seeds it, then reads the offset and total back to learn
    // what the pieces consumed.
    struct State {
      ir::RegisterIdx off_addr = ir::RegisterIdx::invalid();
      ir::RegisterIdx tot_addr = ir::RegisterIdx::invalid();
      ir::OperandIdx capacity = ir::OperandIdx::invalid();
      ir::OperandIdx tup_op = ir::OperandIdx::invalid();
      ir::OperandIdx dst_base = ir::OperandIdx::invalid();
      std::vector<ir::TypeIdx> elem_types;
      std::span<const ast::ExprIdx> arg_exprs;
      // A measuring pass writes nothing and only accrues the total,
      // which is how a growable buffer learns the size to reserve.
      bool measure_only = false;
    };
    // Whether every placeholder's argument is convertible and every
    // `{:.N}` precision names a float; reports the reason when not.
    bool emit_pieces(diag::Span span,
                     const std::vector<analyzer::FmtPiece>& pieces,
                     State& state);
    // Finds a primitive conversion helper declared in the selected
    // packages. Returns the module the signature belongs to.
    const analyzer::CheckedModule::FnSig* find_helper(std::string_view name,
                                                      u32& module) const;
    // Checks a helper's signature against the call the lane emits, so
    // an identity-matched name with the wrong types cannot miscompile.
    bool helper_signature_ok(const analyzer::CheckedModule::FnSig& sig,
                             usize value_count,
                             std::optional<ir::TypeTag> value_tag) const;
    // Formats a primitive through an Alcy free helper: the body owns
    // the spelling or digits, the lane supplies the destination view.
    bool emit_primitive_helper(diag::Span span,
                               std::string_view name,
                               ir::OperandIdx value,
                               std::optional<ir::TypeTag> value_tag,
                               State& state);
    // Formats a finite value in the fixed range through `display_f64`.
    // Returns false without emitting when the helper is not selected or
    // the value needs the exponent form, which the lane still owns.
    bool emit_float_helper(diag::Span span,
                           ir::OperandIdx value,
                           u8 precision,
                           State& state);
    // The usize operand for value.
    ir::OperandIdx usize_imm(u64 value);
    // Moves the running offset by delta bytes.
    void advance(ir::OperandIdx delta, State& state);
    // Adds full to the running total.
    void accumulate(ir::OperandIdx full, State& state);
    // Copies [src, len) into the destination, bounded by its capacity:
    // only the part that fits is copied, while `full` always accrues to
    // the total. A measuring pass skips the copy and keeps the total.
    bool bounded_copy(diag::Span span,
                      ir::OperandIdx src,
                      ir::OperandIdx len,
                      ir::OperandIdx full,
                      State& state);
    // Interns `bytes` as a string constant and hands back the operands
    // naming its pointer and its length.
    bool const_str(const std::string& bytes,
                   ir::OperandIdx& ptr_out,
                   ir::OperandIdx& len_out);
    // Writes `byte` when `present` holds and a blank otherwise.
    bool emit_optional_byte(diag::Span span,
                            u8 byte,
                            ir::RegisterIdx present,
                            State& state);
    // Formats a nominal through `fmt`'s `Display`: the method's
    // rendering is copied as far as the destination has room, and the
    // total length is what a destination of its own would have taken.
    bool emit_display_piece(diag::Span piece_span,
                            ir::RegisterIdx elem_addr,
                            ir::TypeIdx elem_ty,
                            const analyzer::CheckedModule::CallTarget* target,
                            State& state);
    // Lowers a variadic call's remaining arguments into the tuple the
    // expansion reads: one field per argument, allocated and
    // stored like a tuple literal. `first` is the index of the first
    // collected argument; an empty rest yields `()` and no tuple.
    bool lower_rest_tuple(std::span<const ast::ExprIdx> args,
                          usize first,
                          diag::Span span,
                          Val& out,
                          std::vector<ir::TypeIdx>& elem_types,
                          std::vector<ir::TypeIdx>& arg_types);

    Lowerer& owner_;
  };
  Fmt fmt_lowering_{*this};
  Val lower_expr(ast::ExprIdx expr, const ir::TypeIdx* expected);
  Val lower_asm(ast::ExprIdx expr);
  Val lower_literal_zero(ir::TypeIdx type, diag::Span span);
  void lower_stmt(ast::StmtIdx stmt);
  Val lower_block(ast::BlockIdx block,
                  const ir::TypeIdx* expected,
                  bool scope_record = true);
  std::vector<OwnershipEvent> ownership_;
  std::vector<EndSite> end_sites_;
  u32 record_seq_ = 0;
  // The receiver of the function being lowered when that function is a
  // destructor. The destructor's body ends it, so the walk does not
  // end it again: there is no way to spell a partly ended value, and
  // the body is where the decision of what is still held lives
  u32 end_exempt_ = base::INVALID_IDX;
  void record_end(u32 mark, diag::Span span);
  // The locals whose type ends with code, ascending by local, folded in as
  // the table grows: an end site lists the ones above its mark.

  void reset_locals();
  void sync_dropping();
  void record_event(OwnershipEvent::Kind kind,
                    u32 local,
                    std::vector<u32> path,
                    diag::Span span);
  // Records one named binding for the debugger, beside the address
  // name the borrow pass reads. Unnamed bindings record nothing.
  void record_debug_var(ir::RegisterIdx addr,
                        std::string_view name,
                        ir::TypeIdx type,
                        diag::Span decl,
                        bool is_param);
  void record_place_end(OwnershipEvent::Kind kind,
                        ir::OperandIdx place,
                        ir::TypeIdx type,
                        diag::Span span,
                        ir::BlockIdx block);
  void record_drop_in_place(ir::OperandIdx place,
                            ir::TypeIdx type,
                            diag::Span span);
  // Ends a place the construct holding it discards: the value goes where
  // it stands, and the place it came from stays the borrow checker's to
  // retire when the construct takes the whole.
  void record_discard(ir::OperandIdx place,
                      ir::TypeIdx type,
                      diag::Span span,
                      ir::BlockIdx block);
  // Records a store that replaces the value at an address no path names.
  // `root` is the local the address came from, or `INVALID_IDX`.
  void record_store_element(ir::OperandIdx place,
                            ir::TypeIdx type,
                            u32 root,
                            diag::Span span);
  // Ends the value at `place` now by calling its glue, the way the
  // drop pass ends a local. The expansion's collected tuple is not a
  // source binding, so the pass cannot schedule its end; the call site
  // ends it once every piece has read the arguments.
  void emit_drop_glue_call(ir::OperandIdx place,
                           ir::TypeIdx type,
                           diag::Span span);
  // Ends each collected argument at its field of the tuple. The
  // fields hold lowering's slot copies, so the glue is looked up by
  // the argument type the checker settled instead.
  void emit_collected_drop(ir::OperandIdx tuple_place,
                           std::span<const ir::TypeIdx> arg_types,
                           diag::Span span);

  // Hands the journals and the function's streams to the drop pass,
  // which solves ownership per place and places the ends.
  // Runs after a body is lowered and before its blocks are published.
  void place_ends();
  // The drop pass's tables, which it clears and refills one function at
  // a time.
  DropWorkingSet drop_working_set_;

  // Drops the instructions no block owns and renumbers every index the
  // tables keep, so an instruction in the table is one a block runs.
  void compact_instrs();

  [[gnu::always_inline]] bool runs_destructor(ir::TypeIdx type) const {
    return walks_destructor(pkg.needs_drop, builder, type_origins_, type);
  }
  // Whether ending a value of the type can run code. A type that names
  // a parameter may once the substitution says what it stands for, so
  // a parametric body records the end and the specialization decides
  bool may_end(ir::TypeIdx type) const;
  bool is_destructor(ast::ItemIdx item) const;
  // Which items are a destructor, gathered once from the checked package.
  // Lowering asks this of every function it lowers, and answering by walking
  // every method in the package charged each function for the whole package.
  std::vector<bool> drop_items_;
  void mark_drops();
  // Re-derives the per-type destructor and anchor tables over the whole
  // storage, so the artifact carries an answer for every type rather
  // than only the ones the analyzer happened to measure.
  void complete_traits();
  // Grows the trait tables to the current type count, filling each gap
  // with the structural answer its readers would compute, so an entry
  // can be placed at a shape the lowering just interned.
  void ensure_traits_parallel();
  // Where each type copy came from, and where each struct's shape is
  // recorded, both answered by table.
  // The origin each interned copy came from, parallel to the type table
  // with INVALID_IDX for the types that are their own origin.
  std::vector<u32> type_origins_;
  std::unordered_map<u32, const analyzer::CheckedModule::StructInfo*> structs_;
  // An enumeration's shape and where a path's variant was recorded, by what a
  // caller knows when it asks. Each was a walk over every module in the
  // package, so one question cost the package.
  std::unordered_map<u32, const analyzer::CheckedModule::EnumInfo*> enums_;
  std::unordered_map<u64, const analyzer::CheckedModule::VariantUse*> variants_;
  std::unordered_map<u32, u32> generic_insts_;
  // A structure's or an enumeration's names as positions into its own list,
  // in name order, for a list long enough that searching it is cheaper than
  // walking it.
  std::unordered_map<u32, std::vector<u32>> name_orders_;
  // Where a specialization key already has an entry. Lowering asks this of
  // every call site, and walking the entries so far to compare keys charged
  // one call site for every function lowered before it.
  std::unordered_map<std::string, u32, FnKeyHash, std::equal_to<>> fn_by_key_;
  // The key of the call being answered, kept across calls so its capacity is
  // taken once. A key is written and read before anything else runs, so the
  // view a caller holds is never invalidated under it.
  std::string fn_key_scratch_;
  // The key of the specialization being looked up, kept across calls so
  // its capacity is taken once.
  std::string specialization_key_scratch_;
  // The items the once-check emitted a parametric body for, so seeding
  // does not also emit their instantiations.
  std::unordered_set<u32> parametric_body_items_;
  // The generic items whose once-checked body was emitted, by item: a
  // call the parametric form records resolves through it.
  std::unordered_map<u32, ir::FunctionIdx> parametric_fn_by_item_;
  // The reverse, for a record that names the emitted body.
  std::unordered_set<u32> parametric_functions_;
  // Specializations every call site reaches, keyed by (item, args).
  std::unordered_map<std::string, u32, FnKeyHash, std::equal_to<>>
      specialization_by_key_;
  // Merged summary storages, by module: the appending ran once, and its
  // bases name every body the module carried.
  std::unordered_map<u32, ir::StorageBases> merged_modules_;
  // The same, by the storage the appending ran for: every module one
  // artifact answers for shares the result, so a package's storage is
  // copied once however many modules name it. The key borrows the
  // run's loaded artifact, which the dependency table owns for as long
  // as the lowering does, so the pointer stays valid.
  std::unordered_map<const ir::Storage*, ir::StorageBases> merged_storages_;
  // Parallel to the type table: whether a type a summary brought in
  // carries a destructor the library measured. Its body did not cross,
  // so ending such a type is refused rather than skipped.
  std::vector<u8> summary_drops_;
  // Whether the pass built its item and instance indexes.
  bool specialize_indexes_ready_ = false;
  // Minted nominal instances by declaring item, so a substitution finds
  // the concrete shape instead of minting a second one.
  std::unordered_map<u32, std::vector<ir::TypeIdx>> struct_instances_;
  std::unordered_map<u32, std::vector<ir::TypeIdx>> enum_instances_;
  // Compiler-owned wrappers (`MaybeUninit`) have no registered
  // declaration item; their instances are keyed by name instead.
  std::unordered_map<u32, std::vector<ir::TypeIdx>> named_struct_instances_;
  std::unordered_map<u32, std::vector<ir::TypeIdx>> named_enum_instances_;
  // Where a function instantiation's arguments are, so a lookup does not have
  // to walk the package's instances: by (item, instantiation) for a body that
  // knows the context it was checked under, by (module, signature slot) for a
  // call site that knows the callee's, and by item alone for the first
  // instance, which is what an entry carrying none falls back to. Built once,
  // in the constructor, where the other indexes are.
  std::unordered_map<u64, u32> fn_args_by_item_;
  std::unordered_map<u64, u32> first_fn_args_by_item_;
  std::unordered_map<u64, u32> fn_args_by_slot_;
  void index_fn_insts();
  void reserve_fn_tables();
  // Where a closure body's entry already is. What names one body is the
  // module, the expression, and the instantiation, so those are the key and
  // the entries under it are compared the way the walk compared them: a
  // bucket can only ever cost a comparison.
  struct ClosureKey {
    u32 mod = 0;
    u32 expr = 0;
    u32 inst = 0;
    bool operator==(const ClosureKey&) const = default;
  };
  struct ClosureKeyHash {
    usize operator()(const ClosureKey& key) const {
      usize hash = key.expr;
      hash = hash * 0x9E3779B97F4A7C15ull ^ key.mod;
      hash = hash * 0x9E3779B97F4A7C15ull ^ key.inst;
      return hash;
    }
  };
  std::unordered_map<ClosureKey, std::vector<u32>, ClosureKeyHash>
      closures_by_key_;
  // The synthesized `Display` bodies, by the type they expand.
  std::unordered_map<u32, u32> display_fn_by_type_;
  // The synthesized drop walks, by the type they end.
  std::unordered_map<u32, u32> drop_fn_by_type_;
  // Interns the recorded names and writes their handles into the
  // entries; false means the shared table is exhausted.
  bool resolve_names();
  // Publishes one reserved entry into the built storage: its signature,
  // its blocks, and the symbol name. Called in reservation order.
  void materialize(const FnEntry& entry, ir::BlockIdxRange blocks);
  void index_origins();
  void index_structs();
  void lower_fn(const FnEntry& entry);
  // Starts a body: the per-function state every entry resets, and the
  // reservation counter catching up with the table clones may have
  // grown between bodies.
  void begin_body();

  // Registers backing the current entry-block parameter list, consumed
  // by lower_fn while binding patterns.
  std::vector<ir::RegisterIdx> pending_params_;
  // Runtime slots of the variadic specialization being lowered. An
  // `args[i]` selection reads the i-th entry while its body is current.
  std::vector<Val> variadic_slots_;
  // True while lowering a definition-site parametric body: comp
  // evaluations there must not record calls whose receiver is still a
  // type parameter.
  bool lowering_parametric_ = false;
  void run();

  ir::BlockParamIdxRange pending_block_params_;
  base::Result<ir::VerifiedStorage, ir::VerificationError> finish(
      ir::StorageState* failed_out = nullptr) &&;
};

}  // namespace lowering
