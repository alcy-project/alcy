// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "borrow/borrow.h"

#include <algorithm>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "borrow/diag_code.h"
#include "diag/bag.h"
#include "diag/origin.h"
#include "diag/span.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/debug/profiler/profile_scope.h"
#include "fpag/debug/profiler/profiler.h"
#include "i18n/messages.h"
#include "ir/common.h"
#include "ir/function.h"
#include "ir/instruction.h"
#include "ir/opcode.h"
#include "ir/storage.h"
#include "ir/symbol_table.h"
#include "ir/type.h"
#include "ir/type_util.h"
#include "lowering/lowering.h"

namespace borrow {

namespace {

constexpr u32 NO_ROOT = 0xFFFFFFFFu;

// A path step is either a field index or a dereference. Reading a place
// of reference type steps through to the referent, which is what makes
// the referent itself nameable: `*b` and `b.field` are `b`'s path plus
// a dereference, so a loan of one is seen to overlap a store to the
// other. A field index can never collide with the marker because the
constexpr u32 DEREF_STEP = 0xFFFFFFFFu;

// A path step for a buffer element a runtime index named. The step
// names no particular element; `steps_match` treats it as matching
// every index, which is what makes a reallocating write conflict
// with a loan into the old block. A constant index is its own step
// instead (see `element_step`), so distinct constant elements do
// not overlap.
constexpr u32 ELEMENT_STEP = 0xFFFFFFFEu;

// Above this many loans in a function, one walk of the root groups costs
// less than one walk of every loan.
constexpr usize ROOT_GROUP_MIN = 64;

// Above this many known field loans, keeping the union row costs less
// than rescanning the field map at every projection.
constexpr usize FIELD_FLOW_MAX = 64;

// A place: a root register (alloca or block parameter) plus a path.
// Moves, borrows, and revives name overlapping places: one path prefixes
// the other (or they are equal). The path is a window on the checker's
// arena, which outlives every place a function builds: naming one copies
// three words, and the steps are appended to the arena once.
struct Place {
  u32 root = NO_ROOT;
  u32 head = 0;
  u32 len = 0;
};

// A moved place and the instruction that retired it. The instruction
// is provenance for diagnostics, not part of the place's identity.
struct MovedPlace {
  Place place;
  u32 pos = 0;
};

// Whether a value of the type can carry a loan: references and
// views directly, aggregates through their fields, and function
// values through the environments they close over. Anything else
// is loan-free, so tracking it would only constrain dead air.
// Runs on cycle-free storage like is_copy_type: value cycles never
// reach here, and references short-circuit instead of recursing.
bool value_may_carry(const ir::Storage& storage, ir::TypeIdx type) {
  const ir::TypeNode& node = storage.types()[type.idx];
  switch (node.tag) {
    case ir::TypeTag::Ref:
    case ir::TypeTag::MutRef:
    case ir::TypeTag::Str:
    case ir::TypeTag::Slice:
    case ir::TypeTag::Func: return true;
    case ir::TypeTag::Struct: {
      const ir::StructType& shape = storage.struct_types()[node.as_struct()];
      for (ir::TypeIdx field : shape.fields) {
        if (value_may_carry(storage, field)) {
          return true;
        }
      }
      return false;
    }
    case ir::TypeTag::Tuple: {
      const ir::TupleType& shape = storage.tuple_types()[node.as_tuple()];
      for (ir::TypeIdx element : shape.elements) {
        if (value_may_carry(storage, element)) {
          return true;
        }
      }
      return false;
    }
    case ir::TypeTag::Array:
      return value_may_carry(storage,
                             storage.array_types()[node.as_array()].element);
    case ir::TypeTag::Enum: {
      const ir::EnumType& shape = storage.enum_types()[node.as_enum()];
      for (ir::EnumVariantTypeIdx vidx = shape.variants.head();
           vidx.idx < shape.variants.head().idx + shape.variants.size();
           vidx = ir::EnumVariantTypeIdx(vidx.idx + 1)) {
        for (ir::TypeIdx field : storage.enum_variant_types()[vidx].fields) {
          if (value_may_carry(storage, field)) {
            return true;
          }
        }
      }
      return false;
    }
    default: return false;
  }
}

bool steps_match(u32 a, u32 b) {
  // An element step stands for whichever element a runtime index named,
  // so it matches any index and any other element step. Comparing two
  // element steps as equal would report a conflict between loans into
  // distinct elements of one buffer, which the source never tied
  // together.
  if (a == ELEMENT_STEP || b == ELEMENT_STEP) {
    return true;
  }
  return a == b;
}

bool overlaps(const Place& a, const Place& b, std::span<const u32> steps) {
  if (a.root != b.root) {
    return false;
  }
  const u32 common = a.len < b.len ? a.len : b.len;
  for (u32 i = 0; i < common; ++i) {
    if (!steps_match(steps[a.head + i], steps[b.head + i])) {
      return false;
    }
  }
  return true;
}

struct Loan {
  u32 reg = NO_ROOT;
  Place place;
  bool exclusive = false;
  // The instruction that created the loan. A check never sees a loan
  // that is not born yet.
  u32 birth = 0;
  // Summary token for a parameter alloca: carries the parameter
  // index so return-reachability becomes a summary. Never conflicts;
  // reification propagates the caller's own loans instead.
  u32 param = NO_ROOT;
  // The loan this one is a reborrow of. A copy of a reference stands
  // behind the loan it was read out of, which is what keeps the copy
  // from conflicting with that loan. A loan only names a parent born
  // before it, so the chain reaches NO_ROOT in bounded steps.
  u32 parent = NO_ROOT;
  // The loan stands for a region reached through a parameter, so its
  // place records what the caller passed rather than a place this
  // function may claim. Everything inside that place is still the
  // receiver's to use.
  bool param_derived = false;
};

// The loans that stand on one placement root, and the exclusive ones among
// them. A shared loan is live over a read without forbidding it, so a
// question only an exclusive loan can answer reads the shorter list, which
// keeps a function taking many shared borrows of one place linear.
struct RootGroup {
  std::vector<u32> all;
  std::vector<u32> exclusive;
};

// One way a returned reference reaches a parameter: which parameter,
// and the path from that parameter to the reference. An empty path is
// the parameter itself; a field index names a projection through it.
// Callers keep every entry alive, which is the conjunction the region
// model requires of conditional joins and struct composition alike.
struct SummaryEntry {
  u32 param = NO_ROOT;
  std::vector<u32> path;
  bool exclusive = false;
};

// A whole-slot store retires the loans of the old value and carries
// the loans of the new one. Events apply only within their block:
// another block may be reached without executing the store.
struct OverwriteEvent {
  u32 block = 0;
  u32 pos = 0;
  u32 loan = 0;
  bool alive = false;
};

// A loan known to reach an aggregate through one field. Provenance is
// filtered only while the whole aggregate's construction is understood.
struct FieldLoan {
  Place place;
  u32 loan = 0;
};

enum class FieldState : u8 { Untracked, Complete, Opaque };

// A register's loan set: a window on the checker's arena. Naming a row copies
// another row's window instead of its loans, and appending to a shared window
// first moves it to the arena's end, so a function's flow costs an append
// rather than a heap block per register it names.
struct FlowRow {
  std::vector<u32>* arena = nullptr;
  u32 head = 0;
  u32 len = 0;

  // A window moves as the arena grows, so the iterator reads through the row
  // rather than caching the arena's data.
  class Iter {
   public:
    Iter(const FlowRow& row, u32 pos) : row_(row), pos_(pos) {}
    u32 operator*() const { return (*row_.arena)[row_.head + pos_]; }
    Iter& operator++() {
      ++pos_;
      return *this;
    }
    bool operator!=(const Iter& other) const { return pos_ != other.pos_; }

   private:
    const FlowRow& row_;
    u32 pos_;
  };

  Iter begin() const { return Iter(*this, 0); }
  Iter end() const { return Iter(*this, len); }
  void clear() { len = 0; }

  bool contains(u32 loan) const {
    for (u32 held : *this) {
      if (held == loan) {
        return true;
      }
    }
    return false;
  }

  void push_back(u32 loan) {
    std::vector<u32>& steps = *arena;
    if (head + len == steps.size()) {
      steps.push_back(loan);
      ++len;
      return;
    }
    const u32 moved = static_cast<u32>(steps.size());
    steps.resize(moved + len + 1);
    for (u32 i = 0; i < len; ++i) {
      steps[moved + i] = steps[head + i];
    }
    steps[moved + len] = loan;
    head = moved;
    ++len;
  }
};

class Checker {
 public:
  Checker(const lowering::LoweredPackage& lowered,
          const ir::Storage& storage,
          diag::DiagBag& bag,
          ir::SymbolTable& strings,
          debug::Profiler* profiler = nullptr)
      : lowered(lowered),
        storage(storage),
        bag(bag),
        strings(strings),
        profiler(profiler) {}

  // Reports a compiler bug the way the lowering does: a diagnostic in
  // the bag stops the build, and `failed_` stops the sweeps that would
  // otherwise keep reading the state the bug left behind. Only the
  // first failure reports; the rest would only repeat it.
  void fail_internal(std::string_view what) {
    if (failed_) {
      return;
    }
    failed_ = true;
    std::string detail(what);
    if (cur_pos_ != ~0u) {
      detail += " (instruction ";
      detail += std::to_string(cur_pos_);
      detail += ')';
    }
    const u32 index = bag.emit<i18n::Key::BorrowInternalError>(
        DiagCode::Internal, diag::Span{}, detail);
    if (cur_pos_ < lowered.instr_traces.size()) {
      const u32 row = lowered.instr_traces[cur_pos_];
      if (row != lowering::LoweredPackage::NO_SPECIALIZATION_TRACE &&
          row < lowered.specialization_traces.size()) {
        const std::string_view text =
            i18n::text<i18n::Key::BorrowInstantiatedHere>(bag.language());
        (void)bag.relate(index, [&](diag::DiagnosticBuilder& builder) {
          for (const diag::Span span : lowered.specialization_traces[row]) {
            builder.related(span, text, diag::AnnotationRole::Evaluation);
          }
        });
      }
    }
  }

  const lowering::LoweredPackage& lowered;
  const ir::Storage& storage;
  diag::DiagBag& bag;
  // The instruction being checked, for the specialization trace a
  // reported diagnostic carries. Invalid outside the instruction walk.
  u32 cur_pos_ = ~0u;
  ir::SymbolTable& strings;
  // Where the trace events go, or nothing. The two sweeps - summaries,
  // then the check - run function by function on the caller's thread,
  // and each function body gets its own region under "borrow".
  debug::Profiler* profiler = nullptr;
  // Set by fail_internal when a bounded fixpoint runs out: the sweeps
  // stop rather than check the rest of the package against state that
  // never settled.
  bool failed_ = false;

  // Per-function scratch, indexed by global register.
  std::vector<u32> home;
  // A place path is a handful of steps, and forward names one per
  // instruction that carries a place, so a row is a window on a shared arena
  // rather than a vector of its own: naming a path appends its steps and the
  // row holds where they start, which keeps the copy off the heap.
  std::vector<u32> path_steps_;
  std::vector<u32> path_head;
  std::vector<u32> path_len;
  std::vector<u32> flow_steps;
  std::vector<FlowRow> flow;
  // Replacement history for whole-slot stores, indexed by slot register.
  std::vector<std::vector<OverwriteEvent>> overwrite_events;
  std::vector<u8> slot_initialized;
  // Field provenance for aggregates built from direct borrows and
  // transparent copies. An opaque aggregate keeps the old union behavior.
  std::vector<std::vector<FieldLoan>> field_loans;
  std::vector<FieldState> field_states;
  bool field_filter_allowed = false;
  std::vector<Loan> loans;
  // The ids the loans were taken under, and, for each placement root, the
  // ids of the loans that stand on it: a loan can only conflict with a
  // place of its own root, so a check reads the group instead of the whole
  // set once the set is long enough for the groups to pay for themselves.
  std::vector<u32> loan_ids;
  std::unordered_map<u32, RootGroup> loans_by_root;
  // How many loans the root index covers: it runs only once the set is long
  // enough to want it, and then keeps up with the loans taken after it.
  usize indexed_loans = 0;
  // The loans a parameter's region stands under: the summary tokens seeded
  // for the parameter allocas and the loans projected from them. A check for
  // a parameter place would otherwise walk every loan a function has, which
  // is what makes a wide function's check outgrow its work.
  std::vector<u32> param_loan_ids;
  usize scanned_param_loans = 0;
  // Two-phase borrows: an exclusive receiver whose only use is the call
  // it serves. The borrow is a reservation until the call activates it,
  // so the argument evaluation between the two is the window
  // opens for reads of the place.
  std::vector<u8> reserved_receiver;
  // What the package named, by the address it named, and the captured
  // addresses among it. Both were walks over every name in the package: one
  // per diagnostic, and one per function of every sweep.
  struct NamedAddr {
    std::string_view name;
    // A register can be named more than once, and a parameter is one if any
    // of its names says so.
    bool is_param = false;
  };
  std::unordered_map<u32, NamedAddr> addr_by_register_;
  std::vector<u32> captures_;
  // Scratch for the sweeps: the sets a block's liveness is built in, the
  // successors of a block, and the walks' stacks. Each is cleared where it is
  // used, so the capacity one sweep needed is the capacity the next reuses.
  std::vector<u32> live_in_scratch_;
  std::vector<u32> live_out_scratch_;
  // The loans one block's live-out set holds, marked by stamp. Asking
  // whether a loan is live on exit by scanning that set made the sweep's
  // inner loop as long as the set, once per loan of the function.
  std::vector<u32> live_mark;
  u32 live_stamp = 0;
  std::vector<ir::BlockIdx> succs_scratch_;
  std::vector<ir::BlockIdx> stack_scratch_;
  std::vector<ir::BlockIdx> post_scratch_;
  // The block order the check pass walks, and the state it reads a block
  // with. Both are rebuilt for every function, and both keep the capacity
  // the widest function needed rather than returning it to the heap.
  std::vector<ir::BlockIdx> block_order_;
  std::vector<MovedPlace> state_scratch_;
  // The two states the may-move fixpoint exchanges with its rows.
  std::vector<MovedPlace> move_in_scratch_;
  std::vector<MovedPlace> move_out_scratch_;
  std::vector<u32> use_count_scratch_;
  std::vector<u8> receiver_call_scratch_;
  // The use-after-move findings made in this function, keyed by the span that
  // named the place and the place's root. One expression lowers into several
  // instructions that share its span - a match reads its scrutinee's tag and
  // moves the payload out of it - and the place being gone is one problem at
  // that span, so the first instruction that reaches it reports.
  struct ReportedUse {
    diag::Span span;
    u32 root;
  };
  std::vector<ReportedUse> reported_uses;
  // The findings themselves, keyed by the place's root and the move they
  // report against: every read of one moved value joins the finding the
  // first read made, and a place that was re-initialized and moved again
  // carries a new origin, which starts a finding of its own.
  struct ReportedGroup {
    u32 root;
    u32 origin;
    u32 finding;
  };
  std::vector<ReportedGroup> use_groups;
  // Entry-block allocas holding a block parameter, paired with that
  // parameter's position. Filled by param_allocas per function and read
  // by is_param_root, so both see the same homes.
  std::vector<std::pair<u32, u32>> param_homes;
  // Move states per block, indexed by global block. Joins union
  // predecessor states (a use after a maybe-move is an error);
  // sibling branches stay independent through CFG predecessors.
  // Checks seed from moved_in (before the block's own moves).
  std::vector<std::vector<MovedPlace>> moved_in;
  std::vector<std::vector<MovedPlace>> moved_out;
  // Function summaries (return-regions): the ways a returned
  // reference reaches the parameters, indexed by function. Call sites
  // reify each entry against the matching argument.
  std::vector<std::vector<SummaryEntry>> summaries;
  // Liveness, per block and per loan: the loans still live where a
  // block is entered and where it is left, and the last instruction of
  // a block that reads a loan. A loan's extent is a region rather than
  // a range, so a loan live on one branch is not live on its siblings.
  std::vector<std::vector<u32>> live_in;
  std::vector<std::vector<u32>> live_out;
  // The last-use rows are a few words per block, so a vector per block would
  // spend an allocation on every block to hold them. They are held flat
  // instead: a block's row is loan_stride words at its offset from block_base,
  // which numbers the rows within the function being checked. Sizing the table
  // for the whole program charged every function for every block before it.
  std::vector<u32> loan_last_use;
  u32 loan_stride = 0;
  // Rows the table holds, and the block its first row belongs to.
  u32 rows_allocated = 0;
  u32 block_base = 0;

  // The first word of a block's last-use row. The blocks of a function are one
  // contiguous range, so the offset is the distance from the first of them.
  usize row_offset(ir::BlockIdx bidx) const {
    return static_cast<usize>(bidx.idx - block_base) * loan_stride;
  }
  // CFG shape for the two fixpoints, and the first and last instruction of
  // each block. Indexed by global block, and filled by build_preds and
  // compute_liveness for one function at a time.
  std::vector<std::vector<ir::BlockIdx>> preds;
  // Successors of every block of the function being fixed, held flat: block
  // b's row is succ_len[b] entries at succ_head[b]. A terminator does not
  // change while its function is checked, so each sweep of the backward
  // fixpoint reads the rows instead of re-deriving the targets.
  std::vector<ir::BlockIdx> succ_flat;
  std::vector<u32> succ_head;
  std::vector<u32> succ_len;
  std::vector<u32> block_first;
  std::vector<u32> block_last;
  // Visit marks for the block walk, stamped per call so the table is sized
  // once and never cleared.
  std::vector<u32> walk_mark;
  u32 walk_stamp = 0;
  // The range of registers each function names, so that clearing one walks
  // its registers rather than its instructions. A row is filled when the
  // checker first visits the function; a set flag says the row is complete.
  std::vector<u32> fn_reg_lo;
  std::vector<u32> fn_reg_hi;
  std::vector<u8> fn_reg_indexed_;
  // Whether a type carries a reference is a property of the type, and the
  // module's types do not change while it is checked, so the walk over the
  // shape of a type runs once and every load or indirect result that asks
  // reads the answer. 0 is unanswered, 1 says no, 2 says yes.
  std::vector<u8> carry_memo_;
  // Whether a function can hand one of its loans back to its caller, which is
  // the only thing a summary records: an entry is read from the loans of the
  // returned register, and a loan only ever names a register that carries a
  // reference. The summary sweep skips the functions that cannot, and gives up
  // entirely on a package where no function returns a reference.
  std::vector<u8> may_return_loan_;
  // Whether a function holds an instruction that can be diagnosed: a loan is
  // taken by a borrow and a moved place is made by a move, so a function with
  // neither has no conflict, no use after a move and no escape to report, and
  // its body is not walked. A function that hands a loan back keeps its walk,
  // because the escape check reads the loans of the returned register.
  std::vector<u8> needs_body_check_;

  std::span<const u32> steps_of(u32 reg) const {
    return std::span<const u32>(path_steps_.data() + path_head[reg],
                                path_len[reg]);
  }

  std::span<const u32> steps_of(const Place& place) const {
    return std::span<const u32>(path_steps_.data() + place.head, place.len);
  }

  // Names a window the checker already holds for a register, without copying
  // its steps: both rows read the same steps from then on.
  void set_row(u32 reg, const Place& place) {
    path_head[reg] = place.head;
    path_len[reg] = place.len;
  }

  // A place whose window is another place's extended by the steps a summary
  // recorded.
  Place extend_place(const Place& base, std::span<const u32> steps) {
    const u32 head = static_cast<u32>(path_steps_.size());
    path_steps_.resize(head + base.len);
    for (u32 i = 0; i < base.len; ++i) {
      path_steps_[head + i] = path_steps_[base.head + i];
    }
    path_steps_.insert(path_steps_.end(), steps.begin(), steps.end());
    Place place;
    place.root = base.root;
    place.head = head;
    place.len = base.len + static_cast<u32>(steps.size());
    return place;
  }

  // Appends a path already held in the arena. Both inputs are indices,
  // so growing the arena cannot invalidate them.
  Place extend_place(const Place& base, const Place& suffix) {
    const u32 head = static_cast<u32>(path_steps_.size());
    path_steps_.resize(head + base.len + suffix.len);
    for (u32 i = 0; i < base.len; ++i) {
      path_steps_[head + i] = path_steps_[base.head + i];
    }
    for (u32 i = 0; i < suffix.len; ++i) {
      path_steps_[head + base.len + i] = path_steps_[suffix.head + i];
    }
    Place place;
    place.root = base.root;
    place.head = head;
    place.len = base.len + suffix.len;
    return place;
  }

  void clear_path(u32 reg) { path_len[reg] = 0; }

  void set_step(u32 reg, u32 step) {
    path_head[reg] = static_cast<u32>(path_steps_.size());
    path_len[reg] = 1;
    path_steps_.push_back(step);
  }

  // Naming a path the arena already holds: the steps are copied by index, so
  // growing the arena cannot move the source out from under the copy.
  void copy_path(u32 dst, u32 src) {
    if (dst == src) {
      return;
    }
    const u32 head = path_head[src];
    const u32 len = path_len[src];
    const u32 new_head = static_cast<u32>(path_steps_.size());
    path_steps_.resize(new_head + len);
    for (u32 i = 0; i < len; ++i) {
      path_steps_[new_head + i] = path_steps_[head + i];
    }
    path_head[dst] = new_head;
    path_len[dst] = len;
  }

  // Naming a path held outside the arena: a loan's place, or one a summary
  // projection wrote.
  void set_path(u32 dst, std::span<const u32> steps) {
    path_head[dst] = static_cast<u32>(path_steps_.size());
    path_len[dst] = static_cast<u32>(steps.size());
    path_steps_.insert(path_steps_.end(), steps.begin(), steps.end());
  }

  void push_path_step(u32 reg, u32 step) {
    const u32 head = path_head[reg];
    const u32 len = path_len[reg];
    // A row still at the arena's end grows in place; any other has its steps
    // written again behind the new one.
    if (static_cast<usize>(head) + len == path_steps_.size()) {
      path_steps_.push_back(step);
      path_len[reg] = len + 1;
      return;
    }
    const u32 new_head = static_cast<u32>(path_steps_.size());
    path_steps_.resize(new_head + len + 1);
    for (u32 i = 0; i < len; ++i) {
      path_steps_[new_head + i] = path_steps_[head + i];
    }
    path_steps_[new_head + len] = step;
    path_head[reg] = new_head;
    path_len[reg] = len + 1;
  }

  bool carries_reference(ir::TypeIdx type) {
    u8& memo = carry_memo_[type.idx];
    if (memo == 0) {
      memo = value_may_carry(storage, type) ? 2 : 1;
    }
    return memo == 2;
  }

  const ir::Instruction& instr_at(ir::InstructionIdx idx) const {
    return storage.instrs()[idx];
  }

  ir::TypeTag tag_of(ir::TypeIdx idx) const { return storage.types()[idx].tag; }

  // The trace name for a function: its source spelling. Profiles by
  // what the borrow checker checked, so two functions that share a
  // spelling - instantiations of one generic - read as repeat reports
  // of the same name rather than as one function's work.
  [[nodiscard]] std::string_view fn_name(const ir::Function& fn) const {
    return strings.get(fn.meta.name);
  }

  std::string_view addr_name(u32 reg) const {
    const auto found = addr_by_register_.find(reg);
    return found == addr_by_register_.end() ? "value" : found->second.name;
  }

  bool is_param_root(u32 reg, const ir::Function& fn) const {
    for (ir::BlockParamIdx pidx :
         storage.blocks()[fn.blocks.head()].block_params) {
      if (storage.block_params()[pidx].reg.idx == reg) {
        return true;
      }
    }
    const auto named = addr_by_register_.find(reg);
    if (named != addr_by_register_.end() && named->second.is_param) {
      return true;
    }
    for (const auto& home_entry : param_homes) {
      if (home_entry.first == reg) {
        return true;
      }
    }
    return false;
  }

  // Resolves an address operand to its place. Returns false for
  // non-address values (immediates, computed temporaries).
  bool place_of(const ir::Operand& operand, Place& place) const {
    if (!operand.is<ir::RegisterIdx>()) {
      return false;
    }
    const u32 reg = operand.as_register().idx;
    if (reg >= home.size() || home[reg] == NO_ROOT) {
      return false;
    }
    place.root = home[reg];
    place.head = path_head[reg];
    place.len = path_len[reg];
    return true;
  }

  // The step a constant operand names, when it names one an index
  // step can carry: an integer literal below the wildcard markers.
  // A literal at or above them cannot be told from the markers and
  // names no step.
  std::optional<u32> constant_step(const ir::Operand& operand) const {
    if (!operand.is<ir::ImmutableIdx>()) {
      return std::nullopt;
    }
    const ir::Immutable& imm = storage.immutables()[operand.as_immutable()];
    const ir::TypeTag tag = tag_of(imm.type);
    if (!ir::is_integer_type(tag)) {
      return std::nullopt;
    }
    const u64 value = imm.as_u64_integer(tag);
    if (value >= ELEMENT_STEP) {
      return std::nullopt;
    }
    return static_cast<u32>(value);
  }

  // The path step an ElemOffset names: the constant index when the
  // index operand is a literal or a cast of one, so distinct constant
  // elements split the way array elements do; a runtime index names
  // any element and keeps the wildcard step.
  u32 element_step(const ir::Instruction& instr) const {
    if (instr.operands.size() < 2) {
      return ELEMENT_STEP;
    }
    const ir::Operand& index = storage.operands()[instr.operands.head() + 1];
    if (const std::optional<u32> step = constant_step(index)) {
      return *step;
    }
    if (!index.is<ir::RegisterIdx>()) {
      return ELEMENT_STEP;
    }
    u32 reg = index.as_register().idx;
    for (u32 hops = 0; hops < 8; ++hops) {
      if (reg >= storage.registers().size()) {
        break;
      }
      const ir::InstructionIdx def = storage.registers()[reg].def_idx;
      if (!def.is_valid()) {
        break;
      }
      const ir::Instruction& cast = instr_at(def);
      if (cast.op != ir::Opcode::TypeCast || cast.operands.empty()) {
        break;
      }
      const ir::Operand& src = storage.operands()[cast.operands.head()];
      if (const std::optional<u32> step = constant_step(src)) {
        return *step;
      }
      if (!src.is<ir::RegisterIdx>()) {
        break;
      }
      reg = src.as_register().idx;
    }
    return ELEMENT_STEP;
  }

  // Records a loan and the root it stands on, answering the id it was
  // taken under.
  u32 add_loan(const Loan& loan) {
    const u32 id = static_cast<u32>(loans.size());
    loans.push_back(loan);
    loan_ids.push_back(id);
    return id;
  }

  // Extends the root index over the loans taken since it last ran, keeping
  // each group in the order the loans were taken.
  void index_loans() {
    for (usize index = indexed_loans; index < loans.size(); ++index) {
      const Loan& loan = loans[index];
      RootGroup& group = loans_by_root[loan.place.root];
      group.all.push_back(static_cast<u32>(index));
      if (loan.exclusive) {
        group.exclusive.push_back(static_cast<u32>(index));
      }
    }
    indexed_loans = loans.size();
  }

  // The loans that stand on the place's root, ascending. A loan of another
  // root can never overlap the place, so only these can answer it. A read
  // among reads conflicts with nothing, so a shared borrow asks the group's
  // exclusive loans: a shared one is live over the read without forbidding
  // it, and the rest of the group is dead weight for that question.
  std::span<const u32> conflicts_at_root(const Place& place,
                                         bool exclusive_only) {
    index_loans();
    const auto found = loans_by_root.find(place.root);
    if (found == loans_by_root.end()) {
      return {};
    }
    return exclusive_only ? std::span<const u32>(found->second.exclusive)
                          : std::span<const u32>(found->second.all);
  }

  // Seeds one summary token per parameter alloca before analysis.
  // Parameters arrive already borrowed; the token makes their flow
  // to the return observable without creating conflicts.
  void seed_param_loans(const ir::Function& fn) {
    param_allocas(fn, param_homes);
    for (const auto& [alloca, index] : param_homes) {
      if (alloca >= flow.size()) {
        continue;
      }
      Place place;
      place.root = alloca;
      flow[alloca].push_back(add_loan({alloca, place, false, 0, index}));
    }
  }

  // Names a borrowed capture's place as the referent behind its pointer:
  // the environment holds a reference, so the name stands for what the
  // reference points at, with the dereference in the path. That is what lets
  // a move through the capture be told from a move of an owned value. A moved
  // Copy capture is owned storage and needs none of this.
  void seed_capture(u32 addr) {
    home[addr] = addr;
    set_step(addr, DEREF_STEP);
  }

  // Seeds every capture once, when the scratch is sized; the seeding below
  // covers the ones reset_function clears.
  void seed_all_captures() {
    for (u32 addr : captures_) {
      seed_capture(addr);
    }
  }

  // Re-seeds the captures inside a function's register range, which
  // reset_function cleared with the rest of it. Seeding every capture of the
  // package in every function made the sweep quadratic in the package's
  // closure count.
  void seed_capture_places(u32 reg_lo, u32 reg_hi) {
    auto it = std::lower_bound(captures_.begin(), captures_.end(), reg_lo);
    for (; it != captures_.end() && *it < reg_hi; ++it) {
      seed_capture(*it);
    }
  }

  // A call that takes its receiver exclusively may store what it was handed
  // inside the receiver's region, so the place the receiver names comes to
  // carry the loan of each borrowed argument. Handing that place out of the
  // frame would then hand out a view of storage this frame owns.
  void inherit_argument_loans(const ir::Instruction& instr) {
    if (instr.operands.size() < 3) {
      return;
    }
    const ir::Operand& receiver = storage.operands()[instr.operands.head() + 1];
    if (!receiver.is<ir::RegisterIdx>()) {
      return;
    }
    const u32 receiver_reg = receiver.as_register().idx;
    if (receiver_reg >= storage.registers().size() ||
        tag_of(storage.registers()[receiver_reg].type) != ir::TypeTag::MutRef) {
      return;
    }
    u32 root = NO_ROOT;
    for (const Loan& reserved : loans) {
      if (reserved.reg == receiver_reg && reserved.param == NO_ROOT &&
          reserved.place.root != NO_ROOT) {
        root = reserved.place.root;
        break;
      }
    }
    if (root == NO_ROOT || root >= flow.size()) {
      return;
    }
    for (u32 offset = 2; offset < instr.operands.size(); ++offset) {
      inherit_argument_loan(storage.operands()[instr.operands.head() + offset],
                            root);
    }
  }

  void inherit_argument_loan(const ir::Operand& arg, u32 root) {
    if (!arg.is<ir::RegisterIdx>() || arg.as_register().idx >= flow.size()) {
      return;
    }
    const u32 arg_reg = arg.as_register().idx;
    const ir::TypeTag arg_tag = tag_of(storage.registers()[arg_reg].type);
    if (arg_tag != ir::TypeTag::Ref && arg_tag != ir::TypeTag::MutRef) {
      return;
    }
    for (u32 loan : flow[arg_reg]) {
      if (loan >= loans.size() || loans[loan].param != NO_ROOT) {
        continue;
      }
      // The loan to carry is the one at the outermost end of the chain: a
      // reborrow names the local it was taken from, while the borrow behind
      // it names the storage both read. A chain that ends at a parameter
      // hands nothing of this frame out.
      u32 source = loan;
      while (source < loans.size() && loans[source].parent != NO_ROOT &&
             loans[source].parent < loans.size() &&
             loans[source].parent != source) {
        source = loans[source].parent;
      }
      if (loans[source].param != NO_ROOT || loans[source].param_derived) {
        continue;
      }
      if (!flow[root].contains(source)) {
        flow[root].push_back(source);
      }
    }
  }

  // An aggregate whose construction can be tracked field by field.
  bool aggregate_value(ir::TypeIdx type) {
    switch (tag_of(type)) {
      case ir::TypeTag::Struct:
      case ir::TypeTag::Tuple:
      case ir::TypeTag::Enum:
      case ir::TypeTag::Array: return carries_reference(type);
      default: return false;
    }
  }

  bool direct_borrow(u32 reg) const {
    if (reg >= storage.registers().size()) {
      return false;
    }
    const ir::InstructionIdx def = storage.registers()[reg].def_idx;
    return def.is_valid() && instr_at(def).op == ir::Opcode::Borrow;
  }

  void remember_field(const Place& place, u32 loan) {
    for (const FieldLoan& prior : field_loans[place.root]) {
      if (prior.loan == loan && same_place(prior.place, place)) {
        return;
      }
    }
    field_loans[place.root].push_back(FieldLoan{place, loan});
  }

  // Loads and moves are transparent: the temporary names the same
  // aggregate, so its field paths stay as they are.
  void copy_field_tracking(u32 dst, u32 src) {
    if (dst == src) {
      return;
    }
    field_loans[dst] = field_loans[src];
    field_states[dst] = field_states[src];
  }

  // A whole-aggregate store adds what the destination may now hold.
  // This is a union rather than a replacement: another CFG path may
  // still hold the previous aggregate.
  void merge_field_tracking(const Place& target, u32 value) {
    const u32 root = target.root;
    if (field_states[value] == FieldState::Untracked) {
      if (flow[value].len != 0) {
        field_states[root] = FieldState::Opaque;
      } else if (field_states[root] == FieldState::Untracked) {
        field_states[root] = FieldState::Complete;
      }
      return;
    }
    if (field_states[root] == FieldState::Opaque ||
        field_states[value] == FieldState::Opaque) {
      field_states[root] = FieldState::Opaque;
      return;
    }
    field_states[root] = FieldState::Complete;
    for (const FieldLoan& entry : field_loans[value]) {
      const Place projected = extend_place(target, entry.place);
      remember_field(projected, entry.loan);
    }
  }

  // Records a store into an aggregate field. Only direct borrows and
  // transparent aggregate values make construction more precise; any
  // other reference-carrying value makes the root opaque.
  void record_field_store(const Place& stored, u32 value) {
    const u32 root = stored.root;
    if (field_states[root] == FieldState::Untracked && flow[root].len != 0) {
      field_states[root] = FieldState::Opaque;
    }
    if (aggregate_value(storage.registers()[value].type)) {
      if (field_states[value] == FieldState::Untracked) {
        if (flow[value].len != 0) {
          field_states[root] = FieldState::Opaque;
        }
        return;
      }
      if (field_states[root] == FieldState::Opaque ||
          field_states[value] == FieldState::Opaque) {
        field_states[root] = FieldState::Opaque;
        return;
      }
      field_states[root] = FieldState::Complete;
      for (const FieldLoan& entry : field_loans[value]) {
        const Place projected = extend_place(stored, entry.place);
        remember_field(projected, entry.loan);
      }
      return;
    }
    if (direct_borrow(value)) {
      if (field_states[root] == FieldState::Untracked) {
        field_states[root] =
            flow[root].len == 0 ? FieldState::Complete : FieldState::Opaque;
      }
      if (field_states[root] == FieldState::Complete) {
        for (u32 loan : flow[value]) {
          remember_field(stored, loan);
        }
      }
      return;
    }
    if (flow[value].len != 0) {
      field_states[root] = FieldState::Opaque;
    }
  }

  // Copies a GEP's base row, dropping a loan only when complete field
  // provenance places it exclusively in a different field.
  void project_field_flow(u32 base, u32 dst) {
    const u32 root = home[base];
    if (!field_filter_allowed || field_states[root] != FieldState::Complete ||
        field_loans[root].size() > FIELD_FLOW_MAX) {
      flow[dst] = flow[base];
      return;
    }
    Place target;
    target.root = root;
    target.head = path_head[dst];
    target.len = path_len[dst];
    flow[dst].clear();
    for (u32 loan : flow[base]) {
      bool known = false;
      bool related = false;
      for (const FieldLoan& entry : field_loans[root]) {
        if (entry.loan != loan || entry.place.root != root) {
          continue;
        }
        known = true;
        if (overlaps(entry.place, target, path_steps_)) {
          related = true;
          break;
        }
      }
      if (!known || related) {
        flow[dst].push_back(loan);
      }
    }
  }

  void forward(ir::FunctionIdx fidx) {
    const ir::Function& fn = storage.functions()[fidx];
    // This is a straight-line refinement only. A projection inside a
    // loop or before a call would need to be recomputed when a later
    // store changes the aggregate on the next path.
    field_filter_allowed = fn.blocks.size() == 1;
    if (field_filter_allowed) {
      for (ir::InstructionIdx iidx :
           storage.blocks()[fn.blocks.head()].instrs) {
        if (instr_at(iidx).op == ir::Opcode::Call) {
          field_filter_allowed = false;
          break;
        }
      }
    }
    seed_param_loans(fn);
    ensure_register_bounds(fidx);
    seed_capture_places(fn_reg_lo[fidx.idx], fn_reg_hi[fidx.idx]);
    // Every alloca names its own storage, whichever block holds it.
    // A block is not visited in execution order, so a use in an early
    // block would otherwise miss an alloca defined in a later one.
    for (ir::BlockIdx bidx : fn.blocks) {
      for (ir::InstructionIdx iidx : storage.blocks()[bidx].instrs) {
        const ir::Instruction& instr = instr_at(iidx);
        if (instr.op == ir::Opcode::Alloca && instr.dst.is_valid() &&
            instr.dst.idx < home.size()) {
          home[instr.dst.idx] = instr.dst.idx;
        }
      }
    }
    for (ir::BlockIdx bidx : fn.blocks) {
      const ir::Block& block = storage.blocks()[bidx];
      for (ir::InstructionIdx iidx : block.instrs) {
        forward_instr(bidx, iidx);
      }
    }
  }

  void forward_instr(ir::BlockIdx bidx, ir::InstructionIdx iidx) {
    const ir::Instruction& instr = instr_at(iidx);
    const u32 pos = iidx.idx;
    auto operand_reg = [&](u32 offset, u32& reg) {
      if (offset >= instr.operands.size()) {
        return false;
      }
      const ir::Operand& operand =
          storage.operands()[instr.operands.head() + offset];
      if (!operand.is<ir::RegisterIdx>()) {
        return false;
      }
      reg = operand.as_register().idx;
      return reg < home.size();
    };
    switch (instr.op) {
      case ir::Opcode::Alloca: {
        if (instr.dst.is_valid() && instr.dst.idx < home.size()) {
          home[instr.dst.idx] = instr.dst.idx;
        }
        break;
      }
      case ir::Opcode::Load: {
        u32 addr = NO_ROOT;
        if (!operand_reg(0, addr) || !instr.dst.is_valid()) {
          break;
        }
        // Reading a place of reference type yields the referent, and the
        // referent is a place: home/path carry the read place plus a
        // dereference, and the loan flows on as a reborrow. An
        // aggregate that holds a reference behaves the same way, because
        // loading `H { r: &mut i32 }` copies a reference that still
        // points into the loan. A load of anything else is a *copy*
        // that owns nothing, so the loan stops there: `x := *r` must
        // not look like returning the reference, nor keep the borrow
        // alive past its last use.
        const ir::TypeIdx loaded_ty = storage.registers()[instr.dst.idx].type;
        const ir::TypeTag loaded = tag_of(loaded_ty);
        const bool is_reborrow =
            loaded == ir::TypeTag::Ref || loaded == ir::TypeTag::MutRef;
        // A `str` is a view into someone's buffer, so a copy of one
        // keeps the buffer's loan alive exactly like a copy of a
        // reference does. Without this a view outlives the push that
        // reallocates under it: the loan dies at the copy and the
        // conflict is never reported. An aggregate of scalars - a
        // `Point`, a tuple, an `Option<i32>` - carries nothing, so
        // reading one out of a borrowed place owns its copy outright:
        // `d := v.pop()` on a `Vec<Point>` must not read as a borrow
        // of `v` that refuses the next `v.push`. The predicate is the
        // one an indirect call's result already tracks through.
        const bool loaded_carries = carries_reference(loaded_ty);
        if (loaded_carries) {
          if (overwrite_events[addr].empty()) {
            flow[instr.dst.idx] = flow[addr];
          } else {
            flow[instr.dst.idx].clear();
            for (u32 loan : flow[addr]) {
              if (loan_carried_at(addr, loan, bidx, pos, false)) {
                flow[instr.dst.idx].push_back(loan);
              }
            }
          }
        } else {
          flow[instr.dst.idx].clear();
        }
        if (aggregate_value(loaded_ty)) {
          copy_field_tracking(instr.dst.idx, addr);
        }
        if (is_reborrow) {
          // Reading a reference is not a copy of a pointer: it is a
          // loan on the place the reference points into, so the
          // referent is the place of the loan the reference stands
          // for. Naming the slot that holds the reference instead
          // gives two references to one place two loans that do not
          // overlap, so nothing reports them aliasing and an exclusive
          // loan can be taken from a shared one. A reference with no
          // loan behind it - a parameter of unknown origin - keeps the
          // slot, which names the referent only by convention. The
          // most specific loan is the referent: a reborrow appends its
          // own, longer path after the loans it stands behind, and
          // reading through it names the element or field it was taken
          // of rather than the whole place those loans cover. When a
          // call hands back a reference derived from more than one
          // parameter the summary does not say which place it names,
          // so equally specific loans keep the first; the rule matrix
          // cannot observe the difference, and a summary that could
          // say would remove the choice.
          Place referent;
          for (u32 loan : flow[instr.dst.idx]) {
            if (loan >= loans.size() || loans[loan].place.root == NO_ROOT) {
              continue;
            }
            if (referent.root == NO_ROOT ||
                loans[loan].place.len > referent.len) {
              referent = loans[loan].place;
            }
          }
          // The field a read goes through is part of the place it names:
          // without it every field of one struct is the same place, so
          // two reads of different fields report as aliasing.
          const bool projected =
              addr < path_len.size() && path_len[addr] > referent.len;
          if (projected) {
            referent.head = path_head[addr];
            referent.len = path_len[addr];
          }
          // Only a unique reference can be written through, so only its
          // copy needs a loan of its own: a shared copy cannot change
          // what any other loan reads.
          const bool own_loan = projected && loaded == ir::TypeTag::MutRef;
          if (referent.root != NO_ROOT) {
            home[instr.dst.idx] = referent.root;
            set_row(instr.dst.idx, referent);
          } else if (home[addr] != NO_ROOT) {
            home[instr.dst.idx] = home[addr];
            copy_path(instr.dst.idx, addr);
          } else {
            break;
          }
          if (own_loan) {
            // The copy is charged a loan of its own on the referent
            // rather than inheriting the one it was read out of.
            // Inheriting leaves a write through the field and a read
            // through the copy naming one loan, so the write is
            // authorised by it and a shared borrow of the buffer breaks
            // with nothing to report.
            u32 inherited = NO_ROOT;
            for (u32 loan : flow[addr]) {
              if (loan < loans.size() && loans[loan].place.root != NO_ROOT &&
                  loans[loan].birth < pos) {
                inherited = loan;
                break;
              }
            }

            Place into;
            into.root = home[instr.dst.idx];
            into.head = path_head[instr.dst.idx];
            into.len = path_len[instr.dst.idx];
            Loan fresh;
            fresh.param_derived = root_is_param(into.root);
            fresh.reg = instr.dst.idx;
            fresh.place = into;
            // The loan names the place the copy reads, which is what
            // another write must be checked against. It is not
            // authority to write: the reference's own type is, and a
            // copy that is unique still reaches the caller as a loan
            // of the place rather than as a borrow of the parameter.
            fresh.exclusive = false;
            fresh.birth = pos;
            fresh.parent = inherited;
            flow[instr.dst.idx].clear();
            flow[instr.dst.idx].push_back(add_loan(fresh));
          }

          push_path_step(instr.dst.idx, DEREF_STEP);
        }
        break;
      }
      case ir::Opcode::ExtractValue: {
        // A field projected out of a slice value names the same place:
        // the extracted buffer pointer is usable as the buffer it
        // points at. Anything else keeps today's behavior, where a
        // copied-out field owns nothing: extending liveness there
        // would keep an aggregate's loan alive past a plain field
        // copy, which rejects correct programs.
        u32 src = NO_ROOT;
        if (!operand_reg(0, src) || !instr.dst.is_valid()) {
          break;
        }
        const ir::TypeIdx src_type = storage.registers()[src].type;
        const ir::TypeTag src_tag = tag_of(src_type);
        // A `str` is a view like a slice: its first field is the
        // buffer it reads through, so the buffer half carries the loan
        // the view stands for. Reading it as length owns nothing.
        bool is_slice_value =
            src_tag == ir::TypeTag::Slice || src_tag == ir::TypeTag::Str;
        if (src_tag == ir::TypeTag::Ref || src_tag == ir::TypeTag::MutRef) {
          const ir::TypeIdx pointee =
              storage.ref_types()[storage.types()[src_type].as_ref()].pointee;
          const ir::TypeTag pointee_tag = tag_of(pointee);
          is_slice_value = pointee_tag == ir::TypeTag::Slice ||
                           pointee_tag == ir::TypeTag::Str;
        }
        if (!is_slice_value) {
          break;
        }
        // Only the buffer half stands for the place the view reads
        // through. Copying the length out is a plain integer copy that
        // owns nothing, and letting it keep the loan alive would make
        // `n := slice_len(s)` count as a use of `s`.
        u32 field = 0;
        bool have_field = false;
        if (instr.operands.size() >= 2) {
          const ir::Operand& index_op =
              storage.operands()[instr.operands.head() + 1];
          if (index_op.is<ir::ImmutableIdx>()) {
            const ir::Immutable& imm =
                storage.immutables()[index_op.as_immutable()];
            const ir::TypeTag tag = storage.types()[imm.type.idx].tag;
            if (ir::is_integer_type(tag)) {
              field = static_cast<u32>(imm.as_u64_integer(tag));
              have_field = true;
            }
          }
        }
        if (!have_field || field != 0) {
          flow[instr.dst.idx].clear();
          break;
        }
        if (home[src] != NO_ROOT) {
          home[instr.dst.idx] = home[src];
          copy_path(instr.dst.idx, src);
        } else {
          for (u32 loan : flow[src]) {
            if (loan < loans.size() && loans[loan].place.root != NO_ROOT) {
              home[instr.dst.idx] = loans[loan].place.root;
              set_row(instr.dst.idx, loans[loan].place);
              break;
            }
          }
        }
        flow[instr.dst.idx] = flow[src];
        break;
      }
      case ir::Opcode::GetElementPtr: {
        u32 base = NO_ROOT;
        if (!operand_reg(0, base) || !instr.dst.is_valid()) {
          break;
        }
        if (home[base] == NO_ROOT) {
          break;
        }
        home[instr.dst.idx] = home[base];
        copy_path(instr.dst.idx, base);
        for (u32 offset = 2; offset < instr.operands.size(); ++offset) {
          const ir::Operand& index =
              storage.operands()[instr.operands.head() + offset];
          if (!index.is<ir::ImmutableIdx>()) {
            continue;
          }
          const ir::Immutable& imm = storage.immutables()[index.as_immutable()];
          push_path_step(
              instr.dst.idx,
              static_cast<u32>(imm.as_u64_integer(tag_of(imm.type))));
        }
        project_field_flow(base, instr.dst.idx);
        break;
      }
      case ir::Opcode::EnumFieldAddr: {
        // A variant payload's address names a subplace of the enum the
        // way a GEP names one of a struct: the variant and the field
        // say which payload the loan flows into, so the address keeps
        // the place and its loans (an `Option<&T>` hands a pointer
        // back only while its payload's loan is alive).
        u32 base = NO_ROOT;
        if (!operand_reg(0, base) || !instr.dst.is_valid()) {
          break;
        }
        if (home[base] == NO_ROOT) {
          break;
        }
        home[instr.dst.idx] = home[base];
        copy_path(instr.dst.idx, base);
        for (u32 offset = 1; offset < instr.operands.size(); ++offset) {
          const ir::Operand& index =
              storage.operands()[instr.operands.head() + offset];
          if (!index.is<ir::ImmutableIdx>()) {
            continue;
          }
          const ir::Immutable& imm = storage.immutables()[index.as_immutable()];
          push_path_step(
              instr.dst.idx,
              static_cast<u32>(imm.as_u64_integer(tag_of(imm.type))));
        }
        flow[instr.dst.idx] = flow[base];
        break;
      }
      case ir::Opcode::ElemOffset:
      case ir::Opcode::TypeCast: {
        // `elem_ref` and `uninit_ref` lower to these, and a container's
        // read accessors are built from them, so a loan has to survive
        // both or `Vec::at` hands back a pointer the checker never saw.
        // An element offset names a place inside the buffer it walks
        // from, and the wrapper is representation-transparent, so both
        // keep the source's place and its loans. A raw pointer
        // destination is the exception: raw pointers are outside the
        // region system, so the result carries no loan. The reference
        // the cast read is not the result - a cast of one reads the
        // borrow rather than ending it - and the source's own flow
        // stays as it was.
        u32 src = NO_ROOT;
        if (!operand_reg(0, src) || !instr.dst.is_valid()) {
          break;
        }
        if (ir::is_raw_ptr_type(tag_of(storage.registers()[instr.dst].type))) {
          break;
        }
        if (home[src] == NO_ROOT) {
          break;
        }
        home[instr.dst.idx] = home[src];
        copy_path(instr.dst.idx, src);
        if (instr.op == ir::Opcode::ElemOffset) {
          push_path_step(instr.dst.idx, element_step(instr));
        }
        flow[instr.dst.idx] = flow[src];
        break;
      }
      case ir::Opcode::Move: {
        u32 src = NO_ROOT;
        if (operand_reg(0, src) && instr.dst.is_valid()) {
          flow[instr.dst.idx] = flow[src];
          if (aggregate_value(storage.registers()[instr.dst.idx].type)) {
            copy_field_tracking(instr.dst.idx, src);
          }
        }
        break;
      }
      case ir::Opcode::Borrow: {
        u32 place_reg = NO_ROOT;
        if (!operand_reg(0, place_reg) || !instr.dst.is_valid()) {
          break;
        }
        // A borrow of a raw pointer composed from a reference names the
        // place that reference holds: `&*(r as *T)` is a view of what
        // `r` names, which is how the std's view constructors hand a
        // place back. Writes through the raw pointer stay untracked
        // ; only the safe reborrow reads back into the region
        // system, and the summary of a body that returns such a view
        // records the parameter it derives from.
        for (u32 hops = 0; home[place_reg] == NO_ROOT && hops < 8; ++hops) {
          if (place_reg >= home.size()) {
            break;
          }
          const ir::InstructionIdx def = storage.registers()[place_reg].def_idx;
          if (!def.is_valid()) {
            break;
          }
          const ir::Instruction& cast = instr_at(def);
          if (cast.op != ir::Opcode::TypeCast || cast.operands.empty()) {
            break;
          }
          const ir::Operand& src = storage.operands()[cast.operands.head()];
          if (!src.is<ir::RegisterIdx>()) {
            break;
          }
          place_reg = src.as_register().idx;
        }
        Place place;
        if (place_reg < home.size() && home[place_reg] != NO_ROOT) {
          place.root = home[place_reg];
          place.head = path_head[place_reg];
          place.len = path_len[place_reg];
          const bool exclusive = tag_of(storage.registers()[instr.dst].type) ==
                                 ir::TypeTag::MutRef;
          // A reborrow stands behind the loans already reaching the place
          // it borrows: `&b.n` on a `&Box` is derived from the loan the
          // caller made on `b`. Carrying those forward is what lets a
          // return name the parameter it reborrows from, so
          // `fn get(b: &Box) -> &i32 { ret &b.n }` reaches the caller as a
          // loan on the caller's argument rather than a bare pointer.
          flow[instr.dst.idx] = flow[place_reg];
          flow[instr.dst.idx].push_back(static_cast<u32>(loans.size()));
          // A `str` local is a view: a borrow of it names the buffer
          // the view reads through, and the slot that holds the view is
          // the other place the same loan reaches. Both are stated, so
          // a later borrow of the slot and one of the buffer compare as
          // the overlapping loans they are. The slot stands for the
          // view, not for the two words a copy of it owns, which is why
          // copying the view out is still a plain copy.
          // The loan this one is taken through: the closest enclosing
          // exclusive loan on the address, or the first one there is.
          // Recording it is what lets a reborrow be told apart from a
          // second, competing borrow of the same place.
          u32 parent = NO_ROOT;
          for (u32 held : flow[place_reg]) {
            if (held >= loans.size()) {
              continue;
            }
            if (parent == NO_ROOT || loans[held].exclusive) {
              parent = held;
            }
            if (loans[held].exclusive) {
              break;
            }
          }
          const auto mint = [&](Place named) {
            Loan fresh;
            fresh.param_derived = root_is_param(named.root);
            fresh.reg = instr.dst.idx;
            fresh.place = named;
            fresh.exclusive = exclusive;
            fresh.birth = pos;
            fresh.parent = parent;
            (void)add_loan(fresh);
          };
          if (place.len == 0 && place.root < storage.registers().size() &&
              tag_of(storage.registers()[place.root].type) ==
                  ir::TypeTag::Str) {
            Place slot;
            slot.root = place.root;
            mint(slot);
          }
          mint(place);
        }
        break;
      }
      case ir::Opcode::Store: {
        u32 value = NO_ROOT;
        u32 addr = NO_ROOT;
        if (!operand_reg(0, value) || !operand_reg(1, addr)) {
          break;
        }
        Place slot;
        const ir::TypeTag slot_tag = tag_of(storage.registers()[addr].type);
        const bool reference_slot =
            slot_tag == ir::TypeTag::Ref || slot_tag == ir::TypeTag::MutRef;
        const bool whole_slot =
            place_of(storage.operands()[instr.operands.head() + 1], slot) &&
            slot.root == addr && slot.len == 0;
        if (reference_slot && whole_slot) {
          if (slot_initialized[addr] != 0) {
            for (u32 old : flow[addr]) {
              if (!flow[value].contains(old) &&
                  loan_carried_at(addr, old, bidx, pos, false)) {
                overwrite_events[addr].push_back(
                    OverwriteEvent{bidx.idx, pos, old, false});
              }
            }
            for (u32 fresh : flow[value]) {
              if (!loan_carried_at(addr, fresh, bidx, pos, false)) {
                overwrite_events[addr].push_back(
                    OverwriteEvent{bidx.idx, pos, fresh, true});
              }
            }
          }
          slot_initialized[addr] = 1;
        }
        if (whole_slot) {
          if (aggregate_value(storage.registers()[value].type)) {
            merge_field_tracking(slot, value);
          }
        } else {
          Place stored;
          if (place_of(storage.operands()[instr.operands.head() + 1], stored)) {
            record_field_store(stored, value);
          }
        }
        auto union_loan = [&](u32 target, u32 loan) {
          if (target >= flow.size()) {
            return;
          }
          for (u32 prior : flow[target]) {
            if (prior == loan) {
              return;
            }
          }
          flow[target].push_back(loan);
        };
        for (u32 loan : flow[value]) {
          union_loan(addr, loan);
        }
        // Spills into aggregates keep the holder live: field stores
        // also join the place root, so whole-aggregate uses observe
        // field loans when computing expiry.
        Place stored;
        if (place_of(storage.operands()[instr.operands.head() + 1], stored)) {
          for (u32 loan : flow[value]) {
            union_loan(stored.root, loan);
          }
        }
        break;
      }
      case ir::Opcode::Call: {
        if (instr.operands.empty()) {
          break;
        }
        inherit_argument_loans(instr);
        const ir::Operand& callee = storage.operands()[instr.operands.head()];
        if (!instr.dst.is_valid()) {
          break;
        }
        if (!callee.is<ir::FunctionIdx>() &&
            !callee.is<ir::ExternalFunctionIdx>()) {
          // A call through a function value has no summary to
          // reify: the callee is unknown, so the result
          // conservatively carries the loans of every argument
          // and of the value itself. A result that cannot carry
          // loans tracks nothing, the way a call without a
          // destination does.
          if (callee.is<ir::RegisterIdx>()) {
            const ir::TypeIdx dst_type =
                storage.registers()[instr.dst.idx].type;
            if (carries_reference(dst_type)) {
              const bool result_exclusive =
                  storage.types()[dst_type.idx].tag == ir::TypeTag::MutRef;
              bool placed = false;
              // Fresh loans never repeat, so no dedup scan: each
              // source loan makes exactly one.
              const auto carry = [&](u32 reg) {
                if (reg >= flow.size()) {
                  return;
                }
                for (u32 loan : flow[reg]) {
                  if (loan >= loans.size()) {
                    continue;
                  }
                  flow[instr.dst.idx].push_back(add_loan(
                      {instr.dst.idx, loans[loan].place,
                       loans[loan].exclusive || result_exclusive, pos}));
                  if (!placed) {
                    home[instr.dst.idx] = loans[loan].place.root;
                    set_row(instr.dst.idx, loans[loan].place);
                    placed = true;
                  }
                }
              };
              for (u32 offset = 1; offset < instr.operands.size(); ++offset) {
                const ir::Operand& arg =
                    storage.operands()[instr.operands.head() + offset];
                if (!arg.is<ir::RegisterIdx>()) {
                  continue;
                }
                carry(arg.as_register().idx);
              }
              carry(callee.as_register().idx);
            }
          }
          break;
        }
        // External calls have no summary, so their results carry no
        // caller loans.
        if (!callee.is<ir::FunctionIdx>()) {
          break;
        }
        const ir::FunctionIdx target = callee.as_function();
        if (target.idx >= summaries.size()) {
          break;
        }
        const bool result_exclusive =
            tag_of(storage.registers()[instr.dst.idx].type) ==
            ir::TypeTag::MutRef;
        auto union_flow = [&](u32 dst, u32 loan) {
          for (u32 prior : flow[dst]) {
            if (prior == loan) {
              return;
            }
          }
          flow[dst].push_back(loan);
        };
        // Project each entry onto its argument: the result carries a
        // loan on the argument's referent extended by the recorded
        // path, so a loan into one field does not cover the whole
        // argument. The projected loan stands behind the loan the
        // argument carries, since the callee reached its place through
        // that one, which is what keeps a caller's write through the
        // result from being reported against the loan it reborrowed. An
        // entry with an empty path keeps the argument's own loans below.
        // A projected place is exclusive when the entry is or when the
        // result itself is an exclusive reference: returning an
        // exclusive reference derived from a shared one is already
        // rejected where it is taken, so a well-formed callee never
        // records it.
        struct Projected {
          u32 param = NO_ROOT;
          Place place;
        };
        std::vector<Projected> projected;
        for (const SummaryEntry& entry : summaries[target.idx]) {
          if (entry.path.empty()) {
            continue;
          }
          if (entry.param + 1 >= instr.operands.size()) {
            break;
          }
          const ir::Operand& arg =
              storage.operands()[instr.operands.head() + entry.param + 1];
          if (!arg.is<ir::RegisterIdx>() ||
              arg.as_register().idx >= flow.size()) {
            continue;
          }
          Place referent;
          u32 source = NO_ROOT;
          for (u32 loan : flow[arg.as_register().idx]) {
            if (loan < loans.size() && loans[loan].place.root != NO_ROOT) {
              referent = loans[loan].place;
              source = loan;
              break;
            }
          }
          if (referent.root == NO_ROOT) {
            continue;
          }
          const Place place = extend_place(referent, entry.path);
          union_flow(instr.dst.idx,
                     add_loan({instr.dst.idx, place,
                               entry.exclusive || result_exclusive, pos,
                               NO_ROOT, source}));
          projected.push_back({entry.param, place});
        }
        for (const SummaryEntry& entry : summaries[target.idx]) {
          if (entry.param + 1 >= instr.operands.size()) {
            break;
          }
          const ir::Operand& arg =
              storage.operands()[instr.operands.head() + entry.param + 1];
          if (!arg.is<ir::RegisterIdx>() ||
              arg.as_register().idx >= flow.size()) {
            continue;
          }
          for (u32 loan : flow[arg.as_register().idx]) {
            if (loan >= loans.size()) {
              continue;
            }
            // Summary tokens always propagate: a return through this
            // call reaches the caller's caller through them. A real
            // loan strictly inside a projected place is superseded by
            // it and does not propagate; anything else keeps today's
            // behavior.
            if (loans[loan].param == NO_ROOT && !entry.path.empty()) {
              bool covered = false;
              for (const Projected& proj : projected) {
                if (proj.param != entry.param ||
                    proj.place.root != loans[loan].place.root) {
                  continue;
                }
                const Place& wide = loans[loan].place;
                const Place& narrow = proj.place;
                if (wide.len < narrow.len) {
                  bool prefix = true;
                  for (u32 i = 0; i < wide.len; ++i) {
                    if (!steps_match(path_steps_[wide.head + i],
                                     path_steps_[narrow.head + i])) {
                      prefix = false;
                      break;
                    }
                  }
                  if (prefix) {
                    covered = true;
                    break;
                  }
                }
              }
              if (covered) {
                continue;
              }
            }
            union_flow(instr.dst.idx, loan);
          }
        }
        if (!projected.empty() && instr.dst.idx < home.size()) {
          home[instr.dst.idx] = projected.front().place.root;
          set_row(instr.dst.idx, projected.front().place);
        }
        break;
      }
      default: break;
    }
  }

  // Whether a use names the value a slot held at that point. A store's
  // own destination sees the replacement take effect; its source and
  // ordinary instructions see only earlier stores. Events from another
  // block do not apply, since that block may not have executed.
  bool loan_carried_at(u32 reg,
                       u32 loan,
                       ir::BlockIdx bidx,
                       u32 pos,
                       bool overwrite_target) const {
    const std::vector<OverwriteEvent>& events = overwrite_events[reg];
    for (usize i = events.size(); i-- > 0;) {
      const OverwriteEvent& event = events[i];
      if (event.loan != loan || event.block != bidx.idx) {
        continue;
      }
      if (event.pos > pos || (event.pos == pos && !overwrite_target)) {
        continue;
      }
      return event.alive;
    }
    return true;
  }

  // A loan stays live through every use of every value derived from it
  // (moves, loads, and aggregate holders propagate the identity
  // forward), so sequential borrows of one place stop being live while
  // interleaved ones stay so. Liveness is a backward dataflow over the
  // CFG: a loan is live where a value carrying it is read, and live
  // wherever a successor is live. Sibling branches therefore differ,
  // which is what lets a return taken where the loan is already dead
  // end the borrowed value without reporting a conflict.
  void compute_liveness(const ir::Function& fn,
                        const std::vector<ir::BlockIdx>& order) {
    // A loan is last read at the last instruction that reads any
    // register carrying it, in the block that instruction is in.
    for (ir::BlockIdx bidx : fn.blocks) {
      const ir::Block& block = storage.blocks()[bidx];
      u32* const row = loan_last_use.data() + row_offset(bidx);
      for (ir::InstructionIdx iidx : block.instrs) {
        const ir::Instruction& instr = instr_at(iidx);
        for (u32 offset = 0; offset < instr.operands.size(); ++offset) {
          const ir::Operand& operand =
              storage.operands()[instr.operands.head() + offset];
          if (!operand.is<ir::RegisterIdx>()) {
            continue;
          }
          const u32 reg = operand.as_register().idx;
          if (reg >= flow.size()) {
            continue;
          }
          const bool overwrite_target =
              instr.op == ir::Opcode::Store && offset == 1;
          for (u32 loan : flow[reg]) {
            if (loan < loans.size() && iidx.idx > row[loan] &&
                loan_carried_at(reg, loan, bidx, iidx.idx, overwrite_target)) {
              row[loan] = iidx.idx;
            }
          }
        }
      }
    }
    // Backward to a fixed point: a block is live out wherever any
    // successor is live in, and live in wherever it is read on a path
    // that reaches one of them. The CFG rows this reads are the ones
    // build_preds filled before the may-move fixpoint, which runs first.
    for (ir::BlockIdx bidx : fn.blocks) {
      const ir::Block& block = storage.blocks()[bidx];
      if (block.instrs.empty()) {
        continue;
      }
      block_first[bidx.idx] = block.instrs.head().idx;
      block_last[bidx.idx] = block.instrs.head().idx + block.instrs.size() - 1;
    }
    const usize cap = order.size() * 10 + 10;
    // The two sets are built in scratch that each iteration reuses, and
    // assigned into the rows rather than moved out of a fresh vector: a
    // row keeps its capacity and the sweep allocates nothing.
    for (usize iter = 0; iter < cap; ++iter) {
      bool changed = false;
      for (ir::BlockIdx bidx : order) {
        live_out_scratch_.clear();
        if (++live_stamp == 0) {
          std::fill(live_mark.begin(), live_mark.end(), 0);
          live_stamp = 1;
        }
        const u32 stamp = live_stamp;
        const u32 succ_begin = succ_head[bidx.idx];
        const u32 succ_end = succ_begin + succ_len[bidx.idx];
        for (u32 si = succ_begin; si < succ_end; ++si) {
          const ir::BlockIdx succ = succ_flat[si];
          for (u32 loan : live_in[succ.idx]) {
            if (live_mark[loan] == stamp) {
              continue;
            }
            live_mark[loan] = stamp;
            live_out_scratch_.push_back(loan);
          }
        }
        if (live_out_scratch_ != live_out[bidx.idx]) {
          live_out[bidx.idx] = live_out_scratch_;
          changed = true;
        }
        // A loan is live on entry when it is read in this block or live
        // on exit, and it was not born here: a loan born in the block
        // starts at its own birth, so it is never live before it. That
        // exclusion is what stops a loan made in a loop body from
        // wrapping around the back edge and being live on the next
        // entry, where it would outlive the iteration that made it.
        // The marks hold this block's live-out set, and index order keeps
        // the set free of repeats.
        live_in_scratch_.clear();
        const u32 first = block_first[bidx.idx];
        const u32 last = block_last[bidx.idx];
        const u32* const last_use = loan_last_use.data() + row_offset(bidx);
        for (u32 loan = 0; loan < loans.size(); ++loan) {
          const u32 birth = loans[loan].birth;
          if (birth >= first && birth <= last) {
            continue;
          }
          if (last_use[loan] == 0 && live_mark[loan] != stamp) {
            continue;
          }
          live_in_scratch_.push_back(loan);
        }
        if (live_in_scratch_ != live_in[bidx.idx]) {
          live_in[bidx.idx] = live_in_scratch_;
          changed = true;
        }
      }
      if (!changed) {
        return;
      }
    }
    fail_internal(
        "liveness analysis did not converge within the iteration bound");
  }

  // True when `inner` names a place strictly inside `outer`: the same
  // root and a longer path that `outer` opens. A loan that is exclusive
  // over `outer` holds every place inside it, so its holder is the one
  // that decides what happens there.
  bool nests_inside(const Place& outer, const Place& inner) const {
    if (outer.root == NO_ROOT || outer.root != inner.root) {
      return false;
    }
    if (outer.len >= inner.len) {
      return false;
    }
    const std::span<const u32> prefix = steps_of(outer);
    return std::equal(prefix.begin(), prefix.end(), steps_of(inner).begin());
  }

  // The loans of a parameter's region, brought up to date with the loans
  // taken since the last check.
  std::span<const u32> param_loans() {
    const usize count = loans.size();
    for (; scanned_param_loans < count; ++scanned_param_loans) {
      if (loans[scanned_param_loans].param != NO_ROOT) {
        param_loan_ids.push_back(static_cast<u32>(scanned_param_loans));
      }
    }
    return param_loan_ids;
  }

  // True when `root` is where a parameter's referent lives. The caller
  // chose that place, so a loan naming it records what was passed
  // rather than a place this function may claim.
  bool root_is_param(u32 root) {
    for (const u32 id : param_loans()) {
      if (loans[id].place.root == root) {
        return true;
      }
    }
    return false;
  }

  // True when `inner` lies strictly inside a place a parameter names.
  // A function cannot know what its caller passed, so reading inside
  // that region is the receiver being used; whether the region is
  // aliased is decided by the loans the caller holds.
  bool inside_param_region(const Place& inner) {
    for (const u32 id : param_loans()) {
      if (nests_inside(loans[id].place, inner)) {
        return true;
      }
    }
    return false;
  }

  // A loan stands behind the loan it was reborrowed from: the two are
  // valid together by construction, so neither can be the conflict the
  // other is reported against. Two reborrows of one loan name the same
  // authority, which is what a read and a write of one field in a
  // single expression are.
  bool related_loans(u32 a, u32 b) const {
    if (a < loans.size() && b < loans.size() && loans[a].parent != NO_ROOT &&
        loans[a].parent == loans[b].parent) {
      return true;
    }
    for (u32 cur = a, steps = 0; cur < loans.size() && steps < loans.size();
         cur = loans[cur].parent, ++steps) {
      if (cur == b) {
        return true;
      }
      if (loans[cur].parent == NO_ROOT) {
        break;
      }
    }
    for (u32 cur = b, steps = 0; cur < loans.size() && steps < loans.size();
         cur = loans[cur].parent, ++steps) {
      if (cur == a) {
        return true;
      }
      if (loans[cur].parent == NO_ROOT) {
        break;
      }
    }
    return false;
  }

  // Whether one loan stands behind another: a reborrow names the
  // authority it was taken through, and every loan above that one in
  // turn. The relation is directed, since a reborrow being live is what
  // freezes its source, not the other way round.
  bool stands_behind(u32 loan, u32 authority) const {
    for (u32 cur = loan, steps = 0; cur < loans.size() && steps < loans.size();
         cur = loans[cur].parent, ++steps) {
      if (cur == authority) {
        return true;
      }
      if (loans[cur].parent == NO_ROOT) {
        break;
      }
    }
    return false;
  }

  // The loan a reborrow of this address derives from: the first loan
  // the address carries that was born before the read.
  u32 reborrow_parent(u32 addr, u32 pos) const {
    if (addr >= flow.size()) {
      return NO_ROOT;
    }
    for (u32 loan : flow[addr]) {
      if (loan < loans.size() && loans[loan].place.root != NO_ROOT &&
          loans[loan].birth < pos) {
        return loan;
      }
    }
    return NO_ROOT;
  }

  bool live_at(u32 loan, ir::BlockIdx bidx, u32 pos) const {
    if (loan >= loans.size() || loans[loan].birth > pos) {
      return false;
    }
    for (u32 prior : live_out[bidx.idx]) {
      if (prior == loan) {
        return true;
      }
    }
    return loan < loans.size() && loan_last_use[row_offset(bidx) + loan] >= pos;
  }

  void check_place_use(const std::vector<MovedPlace>& moved,
                       const Place& place,
                       diag::Span span,
                       std::string_view action) {
    for (const MovedPlace& gone : moved) {
      if (!overlaps(gone.place, place, path_steps_)) {
        continue;
      }
      // A reading and a move of one place at one span are one problem, so
      // the span that reported already keeps the second quiet. An
      // instruction that recorded no span says nothing about which statement
      // it came from, so it reports on its own.
      if (span.length == 0) {
        report<i18n::Key::BorrowUseAfterMove>(DiagCode::UseAfterMove, span,
                                              addr_name(place.root));
        return;
      }
      for (const ReportedUse& prior : reported_uses) {
        if (prior.root == place.root && prior.span.file == span.file &&
            prior.span.offset == span.offset &&
            prior.span.length == span.length) {
          return;
        }
      }
      reported_uses.push_back(ReportedUse{span, place.root});
      // Uses of one moved place share the one finding: the first use
      // reports it, and every later read of the same move joins as a
      // span of its own. A place that was re-initialized and moved
      // again carries a new origin, which starts a finding of its own.
      for (const ReportedGroup& group : use_groups) {
        if (group.root == place.root && group.origin == gone.pos) {
          (void)bag.relate(
              group.finding, [&](diag::DiagnosticBuilder& builder) {
                builder.related(span, action, diag::AnnotationRole::Peer);
              });
          return;
        }
      }
      const u32 index = report<i18n::Key::BorrowUseAfterMove>(
          DiagCode::UseAfterMove, span, addr_name(place.root));
      (void)bag.label_primary(index, action);
      label_move_origin(index, gone.pos, span);
      use_groups.push_back(ReportedGroup{place.root, gone.pos, index});
      return;
    }
  }

  bool same_place(const Place& a, const Place& b) const {
    if (a.root != b.root || a.len != b.len) {
      return false;
    }
    const std::span<const u32> steps = steps_of(a);
    return std::equal(steps.begin(), steps.end(), steps_of(b).begin());
  }

  bool same_state(const std::vector<MovedPlace>& a,
                  const std::vector<MovedPlace>& b) const {
    if (a.size() != b.size()) {
      return false;
    }
    for (const MovedPlace& entry : a) {
      bool found = false;
      for (const MovedPlace& other : b) {
        if (same_place(entry.place, other.place)) {
          found = true;
          break;
        }
      }
      if (!found) {
        return false;
      }
    }
    return true;
  }

  // Joins carry a predecessor's provenance with its place. Positions
  // are not part of state equality, so two paths that moved the same
  // place converge even though they name different instructions.
  void add_moved(std::vector<MovedPlace>& state,
                 const MovedPlace& entry) const {
    for (const MovedPlace& prior : state) {
      if (same_place(prior.place, entry.place)) {
        return;
      }
    }
    state.push_back(entry);
  }

  // Records where a place was successfully moved. A move of a place
  // that is already moved cannot happen - that is the use-after-move
  // the walk reports - so the provenance stays at the first move
  // rather than following the erroneous one.
  void add_moved(std::vector<MovedPlace>& state,
                 const Place& place,
                 u32 pos) const {
    for (const MovedPlace& prior : state) {
      if (same_place(prior.place, place)) {
        return;
      }
    }
    state.push_back(MovedPlace{place, pos});
  }

  void kill_moved(std::vector<MovedPlace>& state, const Place& place) const {
    for (usize i = 0; i < state.size();) {
      if (overlaps(state[i].place, place, path_steps_)) {
        state[i] = state.back();
        state.pop_back();
      } else {
        ++i;
      }
    }
  }

  // Successor blocks of a terminator; Ret/Unreachable end the path.
  void successors(ir::BlockIdx block, std::vector<ir::BlockIdx>& out) const {
    const ir::Block& blk = storage.blocks()[block];
    if (blk.instrs.empty()) {
      return;
    }
    const ir::Instruction& term = instr_at(
        ir::InstructionIdx(blk.instrs.head().idx + blk.instrs.size() - 1));
    auto push_target = [&](ir::OperandIdx oidx) {
      const ir::Operand& operand = storage.operands()[oidx];
      if (operand.is<ir::BlockIdx>()) {
        out.push_back(operand.as_block());
      }
    };
    switch (term.op) {
      case ir::Opcode::Br:
        if (!term.operands.empty()) {
          push_target(term.operands.head());
        }
        break;
      case ir::Opcode::CondBr:
        if (term.operands.size() == 3) {
          push_target(term.operands.head() + 1);
          push_target(term.operands.head() + 2);
        }
        break;
      case ir::Opcode::Switch:
        for (u32 i = 1; i < term.operands.size(); ++i) {
          push_target(term.operands.head() + i);
        }
        break;
      default: break;
    }
  }

  // Reverse post-order over reachable blocks; unreachable blocks
  // append in layout order so every block still gets a state.
  void reverse_post_order(const ir::Function& fn,
                          std::vector<ir::BlockIdx>& order) {
    // The walk marks blocks with this call's stamp rather than clearing a
    // table sized to the whole program, which would charge every function
    // for every block.
    if (++walk_stamp == 0) {
      std::fill(walk_mark.begin(), walk_mark.end(), 0);
      walk_stamp = 1;
    }
    const u32 stamp = walk_stamp;
    std::vector<ir::BlockIdx>& stack = stack_scratch_;
    std::vector<ir::BlockIdx>& post = post_scratch_;
    std::vector<ir::BlockIdx>& succs = succs_scratch_;
    stack.clear();
    post.clear();
    stack.push_back(fn.blocks.head());
    walk_mark[fn.blocks.head().idx] = stamp;
    while (!stack.empty()) {
      const ir::BlockIdx top = stack.back();
      succs.clear();
      successors(top, succs);
      bool descended = false;
      for (ir::BlockIdx succ : succs) {
        if (succ.idx < walk_mark.size() && walk_mark[succ.idx] != stamp) {
          walk_mark[succ.idx] = stamp;
          stack.push_back(succ);
          descended = true;
        }
      }
      if (!descended) {
        post.push_back(top);
        stack.pop_back();
      }
    }
    for (usize i = post.size(); i-- > 0;) {
      order.push_back(post[i]);
    }
    for (ir::BlockIdx bidx : fn.blocks) {
      if (bidx.idx < walk_mark.size() && walk_mark[bidx.idx] != stamp) {
        order.push_back(bidx);
      }
    }
  }

  // A move of a `Copy` type is a copy: the source stays owned, so the
  // move neither retires the place nor conflicts with a loan. The
  // parametric bodies emit moves for every value before the
  // substitution says whether the type is `Copy`.
  bool copy_move(ir::TypeIdx type) const {
    return ir::is_copy_type(storage.state(), type, lowered.needs_drop,
                            lowered.not_movable);
  }

  // Moves a block state forward without diagnostics.
  void transfer(ir::BlockIdx bidx,
                const std::vector<MovedPlace>& in,
                std::vector<MovedPlace>& out) {
    out = in;
    const ir::Block& block = storage.blocks()[bidx];
    for (ir::InstructionIdx iidx : block.instrs) {
      const ir::Instruction& instr = instr_at(iidx);
      if (instr.op == ir::Opcode::Move && !instr.operands.empty()) {
        Place place;
        const ir::TypeIdx type = storage.operands()[instr.operands.head()].type;
        if (place_of(storage.operands()[instr.operands.head()], place) &&
            !(instr.flags.maybe_copy && copy_move(type))) {
          add_moved(out, place, iidx.idx);
        }
      } else if (instr.op == ir::Opcode::Drop && !instr.operands.empty()) {
        // A placed end leaves the value owned at the edge: the guard
        // behind a maybe has already decided, so what follows owns it.
        Place place;
        if (place_of(storage.operands()[instr.operands.head()], place)) {
          kill_moved(out, place);
        }
      } else if (instr.op == ir::Opcode::Store && instr.operands.size() == 2) {
        Place place;
        if (place_of(storage.operands()[instr.operands.head() + 1], place)) {
          kill_moved(out, place);
        }
      }
    }
  }

  // May-move fixpoint: back-edges carry loop moves to the next
  // iteration (bounded; the place universe is finite).
  void compute_moved(const std::vector<ir::BlockIdx>& order) {
    const usize cap = order.size() * 10 + 10;
    for (usize iter = 0; iter < cap; ++iter) {
      bool changed = false;
      for (ir::BlockIdx bidx : order) {
        move_in_scratch_.clear();
        for (ir::BlockIdx pred : preds[bidx.idx]) {
          for (const MovedPlace& entry : moved_out[pred.idx]) {
            add_moved(move_in_scratch_, entry);
          }
        }
        transfer(bidx, move_in_scratch_, move_out_scratch_);
        // IN is refreshed every visit for the check pass to read;
        // successors are fed from OUT, which alone drives convergence.
        // The rows take the scratch by swap: a state is copied per place of
        // it, and a copy names the same windows either way.
        moved_in[bidx.idx].swap(move_in_scratch_);
        if (!same_state(move_out_scratch_, moved_out[bidx.idx])) {
          moved_out[bidx.idx].swap(move_out_scratch_);
          changed = true;
        }
      }
      if (!changed) {
        return;
      }
    }
    fail_internal(
        "may-move analysis did not converge within the iteration bound");
  }

  // Two-phase borrows: which exclusive receiver borrows serve one call.
  // A `Borrow` whose destination is used exactly once, as the receiver
  // operand of a direct call, is a reservation: the call activates it,
  // and the argument evaluation between the two is the window
  //  opens for reads of the place.
  void collect_reserved(const ir::Function& fn) {
    // Both scratch vectors are sized with the package and cleared per
    // register by reset_function, so counting a function touches only what
    // the function names rather than zeroing every register it cannot.
    const usize registers = use_count_scratch_.size();
    for (ir::BlockIdx bidx : fn.blocks) {
      for (ir::InstructionIdx iidx : storage.blocks()[bidx].instrs) {
        const ir::Instruction& instr = instr_at(iidx);
        const bool direct_call =
            instr.op == ir::Opcode::Call && !instr.operands.empty() &&
            storage.operands()[instr.operands.head()].is<ir::FunctionIdx>();
        for (u32 offset = 0; offset < instr.operands.size(); ++offset) {
          const ir::Operand& operand =
              storage.operands()[instr.operands.head() + offset];
          if (!operand.is<ir::RegisterIdx>()) {
            continue;
          }
          const u32 reg = operand.as_register().idx;
          if (reg >= registers) {
            continue;
          }
          ++use_count_scratch_[reg];
          if (direct_call && offset == 1) {
            receiver_call_scratch_[reg] = 1;
          }
        }
      }
    }
    for (ir::BlockIdx bidx : fn.blocks) {
      for (ir::InstructionIdx iidx : storage.blocks()[bidx].instrs) {
        const ir::Instruction& instr = instr_at(iidx);
        if (instr.op != ir::Opcode::Borrow || !instr.dst.is_valid() ||
            instr.dst.idx >= reserved_receiver.size()) {
          continue;
        }
        reserved_receiver[instr.dst.idx] =
            use_count_scratch_[instr.dst.idx] == 1 &&
                    receiver_call_scratch_[instr.dst.idx] != 0 &&
                    tag_of(storage.registers()[instr.dst].type) ==
                        ir::TypeTag::MutRef
                ? 1
                : 0;
      }
    }
  }

  void check_function(ir::FunctionIdx fidx) {
    const ir::Function& fn = storage.functions()[fidx];
    reported_uses.clear();
    use_groups.clear();
    collect_reserved(fn);
    forward(fidx);
    block_order_.clear();
    reverse_post_order(fn, block_order_);
    reset_blocks(fn, block_order_);
    // Both fixpoints walk the same CFG of the same function, so its rows are
    // built once here.
    build_preds(fn, block_order_);
    compute_moved(block_order_);
    if (failed_) {
      return;
    }
    compute_liveness(fn, block_order_);
    if (failed_) {
      return;
    }
    for (ir::BlockIdx bidx : block_order_) {
      // The row and the scratch trade buffers instead of copying the state:
      // the block walks in with what the row holds and leaves the moved-on
      // state in it, which the next function's reset clears before the row
      // is read again. A state is a handful of places, each of them a window
      // on the shared step arena.
      state_scratch_.swap(moved_in[bidx.idx]);
      const ir::Block& block = storage.blocks()[bidx];
      for (ir::InstructionIdx iidx : block.instrs) {
        check_instr(fn, bidx, iidx, state_scratch_);
      }
      state_scratch_.swap(moved_in[bidx.idx]);
    }
  }

  // Points at the instruction whose effect the report answers to. An
  // origin at the primary span adds nothing; an origin without a span
  // (an instruction the parser recorded no source for) is omitted
  // rather than pointed at a guessed file.
  void label_origin(u32 index,
                    u32 pos,
                    const diag::Span& primary,
                    std::string_view message,
                    diag::AnnotationRole role = diag::AnnotationRole::Context) {
    if (pos >= lowered.instr_spans.size()) {
      return;
    }
    const diag::Span origin = lowered.instr_spans[pos];
    if (origin.file == static_cast<decltype(origin.file)>(~0u) ||
        (origin.file == primary.file && origin.offset == primary.offset &&
         origin.length == primary.length)) {
      return;
    }
    (void)bag.relate(index, [&](diag::DiagnosticBuilder& builder) {
      builder.related(origin, message, role);
    });
  }

  // The instantiation path of the instruction being checked: one
  // evaluation annotation per link, from the clone the instruction
  // lives in out to the body lowered from source. Every instruction of
  // one function shares the clone's chain, so the move or loan birth a
  // label names sits on the same path. A source instruction names no
  // path, and a diagnostic reported outside an instruction walk gets
  // none.
  template <i18n::Key K, typename... Args>
  u32 report(Args&&... args) {
    const u32 index = bag.emit<K>(std::forward<Args>(args)...);
    if (cur_pos_ < lowered.instr_traces.size()) {
      const u32 row = lowered.instr_traces[cur_pos_];
      if (row != lowering::LoweredPackage::NO_SPECIALIZATION_TRACE &&
          row < lowered.specialization_traces.size()) {
        const std::string_view text =
            i18n::text<i18n::Key::BorrowInstantiatedHere>(bag.language());
        (void)bag.relate(index, [&](diag::DiagnosticBuilder& builder) {
          for (const diag::Span span : lowered.specialization_traces[row]) {
            builder.related(span, text, diag::AnnotationRole::Evaluation);
          }
        });
      }
    }
    return index;
  }

  void label_loan_birth(u32 index,
                        const Loan& loan,
                        const diag::Span& primary) {
    label_origin(index, loan.birth, primary,
                 i18n::text<i18n::Key::BorrowBorrowedHere>(bag.language()));
  }

  void label_move_origin(u32 index, u32 pos, const diag::Span& primary) {
    label_origin(index, pos, primary,
                 i18n::text<i18n::Key::BorrowMovedHere>(bag.language()));
  }

  void check_instr(const ir::Function& fn,
                   ir::BlockIdx bidx,
                   ir::InstructionIdx iidx,
                   std::vector<MovedPlace>& moved) {
    const ir::Instruction& instr = instr_at(iidx);
    const u32 pos = iidx.idx;
    cur_pos_ = pos;
    const diag::Span span = iidx.idx < lowered.instr_spans.size()
                                ? lowered.instr_spans[iidx.idx]
                                : diag::Span{};
    auto operand_reg = [&](u32 offset, u32& reg) {
      if (offset >= instr.operands.size()) {
        return false;
      }
      const ir::Operand& operand =
          storage.operands()[instr.operands.head() + offset];
      if (!operand.is<ir::RegisterIdx>()) {
        return false;
      }
      reg = operand.as_register().idx;
      return true;
    };
    auto operand_place = [&](u32 offset, Place& place) {
      if (offset >= instr.operands.size()) {
        return false;
      }
      return place_of(storage.operands()[instr.operands.head() + offset],
                      place);
    };
    // Whether a loan is one the value at this operand already carries,
    // so an access through it is access the loan authorized.
    auto carries_loan = [&](u32 reg, u32 id) {
      if (reg >= flow.size()) {
        return false;
      }
      for (u32 held : flow[reg]) {
        for (u32 cur = held, steps = 0;
             cur < loans.size() && steps < loans.size();
             cur = loans[cur].parent, ++steps) {
          if (cur == id) {
            return true;
          }
          if (loans[cur].parent == NO_ROOT) {
            break;
          }
        }
      }
      return false;
    };
    switch (instr.op) {
      case ir::Opcode::EnumTagLoad:
      case ir::Opcode::Load: {
        // Reading a place is a use, so a read of a moved place is a
        // use-after-move.
        Place place;
        u32 addr_reg = NO_ROOT;
        if (operand_place(0, place)) {
          check_place_use(
              moved, place, span,
              i18n::text<i18n::Key::BorrowUseActionRead>(bag.language()));
          // An exclusive loan freezes the place it covers, reading
          // included. Reading through a loan is exempt, since the
          // address carries the loan it was taken by; reading the same
          // place by another route is the conflict.
          const std::span<const u32> candidates =
              loans.size() < ROOT_GROUP_MIN ? std::span<const u32>(loan_ids)
                                            : conflicts_at_root(place, true);
          for (const u32 id : candidates) {
            const Loan& loan = loans[id];
            if (loan.param != NO_ROOT || !loan.exclusive) {
              continue;
            }
            // Liveness and overlap read a handful of words; the carried-loan
            // walk crosses the flow graph, so it runs only for a loan that
            // could still forbid this read.
            if (!live_at(id, bidx, pos) ||
                !overlaps(loan.place, place, path_steps_)) {
              continue;
            }
            operand_reg(0, addr_reg);
            if (carries_loan(addr_reg, id)) {
              continue;
            }
            // The read that mints a reborrow loan is the reborrow
            // itself: it stands behind this loan, so it is not the
            // conflict the loan is reported against.
            if (instr.dst.is_valid() &&
                stands_behind(reborrow_parent(addr_reg, pos), id)) {
              continue;
            }
            if (inside_param_region(place)) {
              continue;
            }
            // A reserved receiver's window admits a read of data: the
            // call that activates the reservation re-checks the place,
            // so a read that outlives the call still reports. Reading a
            // reference out is not data, so it stays a conflict.
            if (instr.dst.is_valid() && loan.reg < reserved_receiver.size() &&
                reserved_receiver[loan.reg] != 0) {
              const ir::TypeTag loaded =
                  tag_of(storage.registers()[instr.dst.idx].type);
              if (loaded != ir::TypeTag::Ref && loaded != ir::TypeTag::MutRef) {
                continue;
              }
            }
            const u32 index = report<i18n::Key::BorrowConflict>(
                DiagCode::Conflict, span, addr_name(place.root));
            label_loan_birth(index, loan, span);
            break;
          }
        }
        break;
      }
      case ir::Opcode::Move: {
        Place place;
        if (!operand_place(0, place)) {
          break;
        }
        // A `Copy` value moves by copying: nothing is left unowned and
        // no loan is invalidated (its parametric body could not tell).
        if (instr.flags.maybe_copy &&
            copy_move(storage.operands()[instr.operands.head()].type)) {
          break;
        }
        // A place reached through a reference is borrowed content:
        // moving out of it would leave the referent owned twice, by
        // whoever put the reference in the environment and by
        // whoever owns the place it reads. A borrowed capture names
        // exactly such a place, through its environment.
        bool borrowed = false;
        for (u32 step : steps_of(place)) {
          if (step == DEREF_STEP) {
            borrowed = true;
            break;
          }
        }
        if (borrowed) {
          const u32 index = report<i18n::Key::BorrowMoveOutOfBorrow>(
              DiagCode::MoveOutOfBorrow, span, addr_name(place.root));
          (void)index;
          break;
        }
        // : an unmovable value is never moved. The root's type
        // decides, because a part of an unmovable value is reached
        // through borrows only.
        const ir::TypeIdx root_type = storage.registers()[place.root].type;
        if (!ir::is_movable_type(
                storage.state(), root_type, lowered.not_movable,
                [this](ir::TypeIdx idx) {
                  return idx.idx < lowered.type_origins.size() &&
                                 lowered.type_origins[idx.idx] !=
                                     base::INVALID_IDX
                             ? ir::TypeIdx(lowered.type_origins[idx.idx])
                             : idx;
                })) {
          const u32 index = report<i18n::Key::BorrowUnmovableMoved>(
              DiagCode::UnmovableMoved, span, addr_name(place.root));
          (void)index;
          break;
        }
        // A match's own consumption subsumes the parts its arms already
        // moved or ended: the whole stands as the one moved place, and
        // the arms' part markers never read as a second move. A user's
        // move of a place another move already took still conflicts.
        if (instr.flags.subsumes_parts) {
          for (usize i = 0; i < moved.size();) {
            const std::span<const u32> place_steps = steps_of(place);
            const std::span<const u32> gone_steps = steps_of(moved[i].place);
            const bool subsumed =
                moved[i].place.root == place.root &&
                place_steps.size() < gone_steps.size() &&
                std::equal(place_steps.begin(), place_steps.end(),
                           gone_steps.begin());
            if (subsumed) {
              moved[i] = moved.back();
              moved.pop_back();
            } else {
              ++i;
            }
          }
        }
        check_place_use(
            moved, place, span,
            i18n::text<i18n::Key::BorrowUseActionMove>(bag.language()));
        const std::span<const u32> move_candidates =
            loans.size() < ROOT_GROUP_MIN ? std::span<const u32>(loan_ids)
                                          : conflicts_at_root(place, false);
        for (const u32 id : move_candidates) {
          const Loan& loan = loans[id];
          if (loan.param != NO_ROOT) {
            continue;
          }
          if (!live_at(id, bidx, pos) ||
              !overlaps(loan.place, place, path_steps_)) {
            continue;
          }
          const u32 index = report<i18n::Key::BorrowMoveInvalidatesBorrow>(
              DiagCode::UseAfterMove, span, addr_name(place.root));
          label_loan_birth(index, loan, span);
          break;
        }
        add_moved(moved, place, pos);
        break;
      }
      case ir::Opcode::Drop: {
        // A placed end is authorized: the compiler put it where the
        // value is still owned on this path (a guard decides a maybe at
        // run time), so the end's own move is not a use after one.
        Place place;
        if (operand_place(0, place)) {
          kill_moved(moved, place);
        }
        break;
      }
      case ir::Opcode::Borrow: {
        Place place;
        if (!operand_place(0, place)) {
          break;
        }
        check_place_use(
            moved, place, span,
            i18n::text<i18n::Key::BorrowUseActionBorrow>(bag.language()));
        const bool exclusive =
            instr.dst.is_valid() &&
            tag_of(storage.registers()[instr.dst].type) == ir::TypeTag::MutRef;
        // A reborrow is not in conflict with the loan it was taken
        // from: it stands behind that loan and ends with it, which is
        // what rule 1 means by being valid exactly as long as the
        // enclosing borrow. It may not be *more* exclusive than what it
        // derives from, so an exclusive reborrow of a shared loan is
        // still a conflict.
        u32 borrow_source = NO_ROOT;
        (void)operand_reg(0, borrow_source);
        const bool source_holds = borrow_source != NO_ROOT &&
                                  borrow_source < flow.size() &&
                                  flow[borrow_source].len != 0;
        auto derived_from = [&](u32 id) {
          // The address a borrow names carries the loans it was taken
          // through, which is the authority the new loan stands behind.
          if (source_holds) {
            for (u32 cur = id, steps = 0;
                 cur < loans.size() && steps < loans.size();
                 cur = loans[cur].parent, ++steps) {
              for (u32 held : flow[borrow_source]) {
                if (held == cur) {
                  return true;
                }
              }
              if (cur >= loans.size() || loans[cur].parent == NO_ROOT) {
                break;
              }
            }
          }
          for (u32 held : flow[instr.dst.idx]) {
            for (u32 cur = held, steps = 0;
                 cur < loans.size() && steps < loans.size();
                 cur = loans[cur].parent, ++steps) {
              if (cur == id) {
                return true;
              }
              if (loans[cur].parent == NO_ROOT) {
                break;
              }
            }
          }
          return false;
        };
        u32 source = NO_ROOT;
        const bool has_source = operand_reg(0, source);
        const std::span<const u32> candidates =
            loans.size() < ROOT_GROUP_MIN
                ? std::span<const u32>(loan_ids)
                : conflicts_at_root(place, !exclusive);
        for (const u32 id : candidates) {
          const Loan& loan = loans[id];
          if (loan.reg == instr.dst.idx || loan.param != NO_ROOT) {
            continue;
          }
          // Liveness and overlap read a handful of words and reject most
          // of the set; the derivation walks below follow loan chains, so
          // they run only for a loan that still forbids this borrow.
          if (!live_at(id, bidx, pos) ||
              !overlaps(loan.place, place, path_steps_)) {
            continue;
          }
          if (derived_from(id) && !(exclusive && !loan.exclusive)) {
            continue;
          }
          // The read that mints a reborrow stands behind the loan it
          // reborrows from, so that loan - and anything it is itself a
          // reborrow of - is not the conflict this read is reported
          // against.
          if (has_source && stands_behind(reborrow_parent(source, pos), id) &&
              !(exclusive && !loan.exclusive)) {
            continue;
          }
          // A shared borrow during a reserved receiver's window is the
          // read the reservation admits; the activation at the call is
          // what still refuses one that outlives it.
          if (!exclusive && loan.exclusive &&
              loan.reg < reserved_receiver.size() &&
              reserved_receiver[loan.reg] != 0) {
            continue;
          }
          if (exclusive || loan.exclusive) {
            const u32 index = report<i18n::Key::BorrowConflict>(
                DiagCode::Conflict, span, addr_name(place.root));
            label_loan_birth(index, loan, span);
            break;
          }
        }
        break;
      }
      case ir::Opcode::Store: {
        Place place;
        u32 target = NO_ROOT;
        if (operand_reg(1, target) && operand_place(1, place)) {
          // The address of a moved place is not a value that may be
          // passed on. A closure call hands its environment over as the
          // closure variable's own address, so a moved-from closure
          // still reaches the storage its move gave away. A register
          // that names a place without a deref step is that address;
          // one loaded from a reference names the referent, which a
          // move of the slot does not take.
          u32 handed = NO_ROOT;
          Place handed_place;
          if (operand_reg(0, handed) && handed < path_len.size()) {
            const std::span<const u32> steps = steps_of(handed);
            if (std::find(steps.begin(), steps.end(), DEREF_STEP) ==
                    steps.end() &&
                operand_place(0, handed_place)) {
              check_place_use(
                  moved, handed_place, span,
                  i18n::text<i18n::Key::BorrowUseActionRead>(bag.language()));
            }
          }
          kill_moved(moved, place);
          // Writing through a loan is what the loan is for, so a store
          // is exempt from the loans its own address carries. Every
          // other loan reaching the place still forbids it, which is
          // what makes a write through one reference a conflict with a
          // loan taken through another.
          const std::span<const u32> candidates =
              loans.size() < ROOT_GROUP_MIN ? std::span<const u32>(loan_ids)
                                            : conflicts_at_root(place, false);
          for (const u32 id : candidates) {
            const Loan& loan = loans[id];
            if (loan.param != NO_ROOT) {
              continue;
            }
            if (!live_at(id, bidx, pos) ||
                !overlaps(loan.place, place, path_steps_)) {
              continue;
            }
            if (carries_loan(target, id)) {
              continue;
            }
            // The place comes to hold the stored value, so a loan that
            // value carries is still honoured after the write: dropping
            // a view back into the field it was read from is not the
            // write that ends it.
            if (carries_loan(handed, id)) {
              continue;
            }
            // The receiver of a method names its region only by
            // convention: the loan taken for it covers everything the
            // caller passed, so every field and element of it lies
            // inside. A write there is that region being used.
            if (loan.param_derived && nests_inside(loan.place, place)) {
              continue;
            }
            const u32 index = report<i18n::Key::BorrowAssignWhileBorrowed>(
                DiagCode::AssignBorrowed, span, addr_name(place.root));
            label_loan_birth(index, loan, span);
            break;
          }
        }
        break;
      }
      case ir::Opcode::EnumTagSet: {
        // Setting a variant reinitializes the enum place: what was
        // there ends, and the write answers to every loan a store to
        // the place would.
        Place place;
        u32 target = NO_ROOT;
        if (operand_reg(0, target) && operand_place(0, place)) {
          kill_moved(moved, place);
          const std::span<const u32> assign_candidates =
              loans.size() < ROOT_GROUP_MIN ? std::span<const u32>(loan_ids)
                                            : conflicts_at_root(place, false);
          for (const u32 id : assign_candidates) {
            const Loan& loan = loans[id];
            if (loan.param != NO_ROOT) {
              continue;
            }
            if (!live_at(id, bidx, pos) ||
                !overlaps(loan.place, place, path_steps_)) {
              continue;
            }
            if (carries_loan(target, id)) {
              continue;
            }
            const u32 index = report<i18n::Key::BorrowAssignWhileBorrowed>(
                DiagCode::AssignBorrowed, span, addr_name(place.root));
            label_loan_birth(index, loan, span);
            break;
          }
        }
        break;
      }
      case ir::Opcode::Ret: {
        if (instr.operands.empty()) {
          break;
        }
        const ir::Operand& value = storage.operands()[instr.operands.head()];
        if (!value.is<ir::RegisterIdx>() ||
            value.as_register().idx >= flow.size()) {
          break;
        }
        for (u32 loan : flow[value.as_register().idx]) {
          if (loan >= loans.size() || loans[loan].param != NO_ROOT) {
            continue;
          }
          const u32 root = loans[loan].place.root;
          // A `str` local is a view, not storage: its two words point at
          // a buffer someone else owns, so handing the view back does
          // not hand back the local. A `String` owns, so a loan rooted
          // there still escapes. The exemption covers the view's value,
          // which reaches the return through a copy: the loan sits on
          // the register the copy read, not on the returned one. A loan
          // whose own register is the returned one is the address the
          // borrow took of the slot, and that address is the frame's.
          if (root < storage.registers().size() &&
              tag_of(storage.registers()[root].type) == ir::TypeTag::Str &&
              loans[loan].reg != value.as_register().idx) {
            continue;
          }
          if (!is_param_root(root, fn)) {
            const u32 index = report<i18n::Key::BorrowReturnsLocalReference>(
                DiagCode::Escape, span, addr_name(root));
            label_loan_birth(index, loans[loan], span);
            break;
          }
        }
        break;
      }
      case ir::Opcode::Call: {
        // The reservation activates: the callee sees the exclusive
        // borrow, so any other loan still live on the place it covers
        // conflicts. Reads that ended in the argument evaluation are
        // the window two-phase borrows admit.
        if (instr.operands.size() < 2 ||
            !storage.operands()[instr.operands.head()].is<ir::FunctionIdx>()) {
          break;
        }
        const ir::Operand& receiver =
            storage.operands()[instr.operands.head() + 1];
        if (!receiver.is<ir::RegisterIdx>() ||
            receiver.as_register().idx >= reserved_receiver.size() ||
            reserved_receiver[receiver.as_register().idx] == 0) {
          break;
        }
        for (u32 id = 0; id < static_cast<u32>(loans.size()); ++id) {
          const Loan& reserved = loans[id];
          if (reserved.reg != receiver.as_register().idx ||
              reserved.param != NO_ROOT) {
            continue;
          }
          for (u32 other = 0; other < static_cast<u32>(loans.size()); ++other) {
            if (other == id) {
              continue;
            }
            const Loan& loan = loans[other];
            if (loan.param != NO_ROOT || loan.reg == reserved.reg) {
              continue;
            }
            if (!live_at(other, bidx, pos) ||
                !overlaps(loan.place, reserved.place, path_steps_)) {
              continue;
            }
            // A reborrow taken through the receiver stands behind it,
            // the way the borrow rule lets one taken through a loan.
            if (carries_loan(loan.reg, id)) {
              continue;
            }
            // The reservation itself may be the reborrow: a call
            // through a field borrows that field's place out of the
            // loan the receiver already carries, so the loan it names
            // is the one it stands behind, not one competing with it.
            if (reserved.parent != NO_ROOT &&
                related_loans(other, reserved.parent)) {
              continue;
            }
            // The call's own projection reifies the return's borrow of
            // the receiver - it supersedes the reservation's loan in
            // the result rather than riding beside it - so it is the
            // activation's product, not a loan competing with it.
            if (instr.dst.is_valid() && loan.reg == instr.dst.idx) {
              continue;
            }
            const u32 index = report<i18n::Key::BorrowConflict>(
                DiagCode::Conflict, span, addr_name(reserved.place.root));
            label_loan_birth(index, loan, span);
            break;
          }
          break;
        }
        break;
      }
      default: break;
    }
  }

  // Parameter allocas of a function: entry-block stores of
  // block-parameter registers, in declaration order. Each parameter
  // owns exactly one home alloca; destructuring derives from it.
  void param_allocas(const ir::Function& fn,
                     std::vector<std::pair<u32, u32>>& out) {
    out.clear();
    const ir::Block& entry = storage.blocks()[fn.blocks.head()];
    for (ir::InstructionIdx iidx : entry.instrs) {
      const ir::Instruction& instr = instr_at(iidx);
      if (instr.op != ir::Opcode::Store || instr.operands.size() != 2) {
        continue;
      }
      const ir::Operand& value = storage.operands()[instr.operands.head()];
      const ir::Operand& target = storage.operands()[instr.operands.head() + 1];
      if (!value.is<ir::RegisterIdx>() || !target.is<ir::RegisterIdx>()) {
        continue;
      }
      u32 position = 0;
      bool is_param = false;
      for (ir::BlockParamIdx pidx : entry.block_params) {
        if (storage.block_params()[pidx].reg.idx == value.as_register().idx) {
          is_param = true;
          break;
        }
        ++position;
      }
      if (is_param) {
        out.emplace_back(target.as_register().idx, position);
      }
    }
  }

  // Recomputes one summary from current flow: the ways a returned
  // reference reaches the parameters. A loan whose place is rooted at
  // a parameter alloca names that parameter and the path from it; a
  // leading dereference steps out of the parameter slot itself, which
  // the caller's argument already embodies, so it is dropped for a
  // by-reference parameter. Summaries only grow across sweeps.
  bool update_summary(ir::FunctionIdx fidx) {
    const ir::Function& fn = storage.functions()[fidx];
    // Which parameter a root holds. Only the parameter allocas answer this,
    // so the table is the size of a parameter list rather than of the
    // register file.
    const auto param_of = [this](u32 root) -> u32 {
      for (const auto& [alloca, index] : param_homes) {
        if (alloca == root) {
          return index;
        }
      }
      return NO_ROOT;
    };
    std::vector<ir::TypeIdx> param_types;
    for (ir::TypeIdx tidx : fn.meta.param_types) {
      param_types.push_back(tidx);
    }
    std::vector<std::pair<SummaryEntry, bool>> staged;
    for (ir::BlockIdx bidx : fn.blocks) {
      const ir::Block& block = storage.blocks()[bidx];
      if (block.instrs.empty()) {
        continue;
      }
      const ir::Instruction& term = instr_at(ir::InstructionIdx(
          block.instrs.head().idx + block.instrs.size() - 1));
      if (term.op != ir::Opcode::Ret || term.operands.empty()) {
        continue;
      }
      const ir::Operand& value = storage.operands()[term.operands.head()];
      if (!value.is<ir::RegisterIdx>() ||
          value.as_register().idx >= flow.size()) {
        continue;
      }
      for (u32 loan : flow[value.as_register().idx]) {
        if (loan >= loans.size()) {
          continue;
        }
        const Loan& entry = loans[loan];
        u32 param = entry.param;
        std::vector<u32> relpath;
        if (param == NO_ROOT) {
          param = param_of(entry.place.root);
          if (param == NO_ROOT) {
            continue;
          }
          const std::span<const u32> steps = steps_of(entry.place);
          relpath.assign(steps.begin(), steps.end());
          if (param < param_types.size()) {
            const ir::TypeTag ptag = tag_of(param_types[param]);
            if ((ptag == ir::TypeTag::Ref || ptag == ir::TypeTag::MutRef) &&
                !relpath.empty() && relpath.front() == DEREF_STEP) {
              relpath.erase(relpath.begin());
            }
          }
        }
        SummaryEntry candidate{param, std::move(relpath), entry.exclusive};
        const bool candidate_from_token = entry.param != NO_ROOT;
        bool known = false;
        for (const auto& [prior, _] : staged) {
          if (prior.param == candidate.param && prior.path == candidate.path &&
              prior.exclusive == candidate.exclusive) {
            known = true;
            break;
          }
        }
        if (!known) {
          staged.emplace_back(std::move(candidate), candidate_from_token);
        }
      }
    }
    // A token entry names the whole parameter, so it is redundant where
    // a narrower entry names a part of the same parameter: the returned
    // place is the narrower one, and keeping the whole one would make
    // every call site cover the argument it no longer needs to.
    std::vector<SummaryEntry> next;
    for (const auto& [candidate, from_token] : staged) {
      if (from_token) {
        bool narrowed = false;
        for (const auto& [other, other_token] : staged) {
          if (!other_token && other.param == candidate.param &&
              !other.path.empty()) {
            narrowed = true;
            break;
          }
        }
        if (narrowed) {
          continue;
        }
      }
      bool known = false;
      for (const SummaryEntry& prior : next) {
        if (prior.param == candidate.param && prior.path == candidate.path &&
            prior.exclusive == candidate.exclusive) {
          known = true;
          break;
        }
      }
      if (!known) {
        next.push_back(candidate);
      }
    }
    if (next.size() == summaries[fidx.idx].size()) {
      bool same = true;
      for (const SummaryEntry& index : next) {
        bool found = false;
        for (const SummaryEntry& prior : summaries[fidx.idx]) {
          if (prior.param == index.param && prior.path == index.path &&
              prior.exclusive == index.exclusive) {
            found = true;
            break;
          }
        }
        if (!found) {
          same = false;
          break;
        }
      }
      if (same) {
        return false;
      }
    }
    summaries[fidx.idx] = std::move(next);
    return true;
  }

  // Sizes the scratch for the whole program, once. Its entries are indexed
  // by global register, so all of them have to exist, but a function clears
  // only the entries it names rather than every entry.
  void size_scratch() {
    const usize registers = storage.registers().size();
    home.assign(registers, NO_ROOT);
    // One step stands at the arena's head so every empty path reads as a
    // window on it rather than on nothing.
    path_steps_.assign(1, 0);
    path_head.assign(registers, 0);
    path_len.assign(registers, 0);
    flow_steps.clear();
    flow.assign(registers, FlowRow{});
    overwrite_events.assign(registers, {});
    slot_initialized.assign(registers, 0);
    field_loans.assign(registers, {});
    field_states.assign(registers, FieldState::Untracked);
    for (FlowRow& row : flow) {
      row.arena = &flow_steps;
    }
    reserved_receiver.assign(registers, 0);
    use_count_scratch_.assign(registers, 0);
    receiver_call_scratch_.assign(registers, 0);
    const usize blocks = storage.blocks().size();
    live_in.assign(blocks, {});
    live_out.assign(blocks, {});
    moved_in.assign(blocks, {});
    moved_out.assign(blocks, {});
    preds.assign(blocks, {});
    succ_head.assign(blocks, 0);
    succ_len.assign(blocks, 0);
    block_first.assign(blocks, 0);
    block_last.assign(blocks, 0);
    walk_mark.assign(blocks, 0);
    // The flat successor arena and the walk's stacks are cleared per
    // function; sizing them for the whole program here keeps the clear
    // from re-growing a buffer for every function it holds.
    succ_flat.reserve(3 * blocks);
    succs_scratch_.reserve(3);
    stack_scratch_.reserve(blocks);
    post_scratch_.reserve(blocks);
    index_addrs();
    seed_all_captures();
  }

  // Whether the package holds a function the checker walks at all: a borrow
  // or a move can be diagnosed and a returned loan is walked for the escape
  // check. A package with neither needs no table, because every answer a walk
  // would reach is the answer for a function with nothing to walk.
  bool index_function_flags(usize registers) {
    const usize functions = storage.functions().size();
    fn_reg_lo.assign(functions, 0);
    fn_reg_hi.assign(functions, 0);
    fn_reg_indexed_.assign(functions, 0);
    may_return_loan_.assign(functions, 0);
    needs_body_check_.assign(functions, 0);
    bool any = false;
    for (usize fidx = 0; fidx < functions; ++fidx) {
      const ir::Function& fn = storage.functions()[fidx];
      u8 returns_loan = carries_reference(fn.meta.return_type) ? 1 : 0;
      u8 needs_check = 0;
      for (ir::BlockIdx bidx : fn.blocks) {
        for (ir::InstructionIdx iidx : storage.blocks()[bidx].instrs) {
          const ir::Instruction& instr = instr_at(iidx);
          const ir::Opcode op = instr.op;
          if (needs_check == 0 &&
              (op == ir::Opcode::Move || op == ir::Opcode::Borrow)) {
            needs_check = 1;
          } else if (returns_loan == 0 && op == ir::Opcode::Ret &&
                     !instr.operands.empty()) {
            const ir::Operand& value =
                storage.operands()[instr.operands.head()];
            if (value.is<ir::RegisterIdx>() &&
                value.as_register().idx < registers &&
                carries_reference(
                    storage.registers()[value.as_register().idx].type)) {
              returns_loan = 1;
            }
          }
        }
      }
      may_return_loan_[fidx] = returns_loan;
      needs_body_check_[fidx] = needs_check;
      any = any || needs_check != 0 || returns_loan != 0;
    }
    return any;
  }

  // Fills the register range of a function, the lowest and highest register it
  // names as a destination or as a register operand, clamped to the register
  // table: a register past the table cannot be reached through a place, so the
  // range ends at it.
  void index_register_bounds(ir::FunctionIdx fidx) {
    const usize registers = storage.registers().size();
    const ir::Function& fn = storage.functions()[fidx];
    u32 lo = static_cast<u32>(registers);
    u32 hi = 0;
    for (ir::BlockIdx bidx : fn.blocks) {
      for (ir::InstructionIdx iidx : storage.blocks()[bidx].instrs) {
        const ir::Instruction& instr = instr_at(iidx);
        if (instr.dst.is_valid()) {
          lo = std::min(lo, instr.dst.idx);
          hi = std::max(hi, instr.dst.idx + 1);
        }
        for (ir::OperandIdx oidx : instr.operands) {
          const ir::Operand& operand = storage.operands()[oidx];
          if (!operand.is<ir::RegisterIdx>()) {
            continue;
          }
          const u32 reg = operand.as_register().idx;
          lo = std::min(lo, reg);
          hi = std::max(hi, reg + 1);
        }
      }
    }
    fn_reg_hi[fidx.idx] = std::min(hi, static_cast<u32>(registers));
    fn_reg_lo[fidx.idx] = std::min(lo, fn_reg_hi[fidx.idx]);
    fn_reg_indexed_[fidx.idx] = 1;
  }

  // The range is what clearing a function walks, so it is gathered for the
  // functions the checker visits and the operands of the ones it skips are
  // never read.
  void ensure_register_bounds(ir::FunctionIdx fidx) {
    if (fn_reg_indexed_[fidx.idx] == 0) {
      index_register_bounds(fidx);
    }
  }

  // What the package named, by the address it named. A diagnostic asks for one
  // name and this asked by walking every name in the package; the captures are
  // separated out in the same walk because a function seeds them before it
  // looks at an instruction.
  void index_addrs() {
    for (const lowering::LoweredPackage::AddrInfo& entry : lowered.addr_names) {
      auto [named, inserted] = addr_by_register_.emplace(
          entry.addr.idx, NamedAddr{entry.name, entry.is_param});
      if (!inserted) {
        named->second.is_param = named->second.is_param || entry.is_param;
      }
      if (entry.is_capture && entry.addr.idx < home.size()) {
        captures_.push_back(entry.addr.idx);
      }
    }
    // Sorted and deduplicated: a function re-seeds the captures its register
    // range covers, which is a lookup rather than a walk of the package.
    std::sort(captures_.begin(), captures_.end());
    captures_.erase(std::unique(captures_.begin(), captures_.end()),
                    captures_.end());
  }

  // Clears the rows indexed by block that a function reaches, the
  // counterpart of clear_register for the CFG-shaped scratch. The live sets
  // are cleared over the function's block closure rather than its declared
  // blocks, because that is what the fixpoints walk; the last-use rows cover
  // every declared block, since the sweep that fills them reads all of them.
  // The last-use row is sized to the loans the function has, which is why this
  // waits until forward has run.
  void reset_blocks(const ir::Function& fn,
                    const std::vector<ir::BlockIdx>& order) {
    // A row is as wide as the widest function's loan list, and every row the
    // function reads is zeroed below, so a slot keeps no value from the
    // function that used it before.
    block_base = fn.blocks.head().idx;
    const u32 rows = fn.blocks.size();
    if (loans.size() > loan_stride) {
      loan_stride = static_cast<u32>(loans.size());
      rows_allocated = 0;
    }
    if (rows > rows_allocated) {
      rows_allocated = rows;
      loan_last_use.assign(static_cast<usize>(rows_allocated) * loan_stride, 0);
    }
    for (ir::BlockIdx bidx : order) {
      live_in[bidx.idx].clear();
      live_out[bidx.idx].clear();
      moved_in[bidx.idx].clear();
      moved_out[bidx.idx].clear();
      preds[bidx.idx].clear();
      block_first[bidx.idx] = 0;
      block_last[bidx.idx] = 0;
    }
    // Declared order, matching the sweep that fills these rows.
    for (ir::BlockIdx bidx : fn.blocks) {
      std::fill_n(loan_last_use.data() + row_offset(bidx), loans.size(), 0);
    }
    live_mark.assign(loans.size(), 0);
  }

  // Predecessors and successors of the blocks the fixpoints read. The walk
  // covers the function's own blocks as before, and the clearing covers every
  // block the fixpoints reach, which leaves no row another function filled
  // where one is read.
  void build_preds(const ir::Function& fn,
                   const std::vector<ir::BlockIdx>& order) {
    for (ir::BlockIdx bidx : order) {
      preds[bidx.idx].clear();
      succ_len[bidx.idx] = 0;
    }
    succ_flat.clear();
    for (ir::BlockIdx bidx : fn.blocks) {
      // successors appends, so the range belongs to one block.
      const u32 head = static_cast<u32>(succ_flat.size());
      successors(bidx, succ_flat);
      succ_head[bidx.idx] = head;
      succ_len[bidx.idx] = static_cast<u32>(succ_flat.size()) - head;
      for (usize i = head; i < succ_flat.size(); ++i) {
        const ir::BlockIdx succ = succ_flat[i];
        if (succ.idx < preds.size()) {
          preds[succ.idx].push_back(bidx);
        }
      }
    }
  }

  // Clears the scratch for one function. Every register it reads or writes is
  // named by one of its instructions, as a destination or as a register
  // operand, and the places a register stands for are reached through those,
  // so what it does not name cannot be observed through it. Clearing the whole
  // program instead charged every function for every register, which made a
  // package quadratic in its own size.
  void reset_function(ir::FunctionIdx fidx) {
    ensure_register_bounds(fidx);
    const u32 hi = fn_reg_hi[fidx.idx];
    field_filter_allowed = false;
    for (u32 reg = fn_reg_lo[fidx.idx]; reg < hi; ++reg) {
      home[reg] = NO_ROOT;
      clear_path(reg);
      flow[reg].clear();
      overwrite_events[reg].clear();
      slot_initialized[reg] = 0;
      field_loans[reg].clear();
      field_states[reg] = FieldState::Untracked;
      use_count_scratch_[reg] = 0;
      receiver_call_scratch_[reg] = 0;
    }
    loans.clear();
    loan_ids.clear();
    loans_by_root.clear();
    indexed_loans = 0;
    param_loan_ids.clear();
    scanned_param_loans = 0;
    param_homes.clear();
  }

  void run() {
    // Sized for the whole program: a type's shape does not change, so its
    // answer holds across functions.
    carry_memo_.assign(storage.types().size(), 0);
    if (!index_function_flags(storage.registers().size())) {
      return;
    }
    size_scratch();
    summaries.assign(storage.functions().size(), {});
    // A parametric function is borrowed once per specialization, after
    // the pass substitutes the arguments ; borrowing it in
    // its parametric form would read types the borrow rules cannot
    // answer.
    std::vector<bool> parametric(storage.functions().size(), false);
    for (const ir::FunctionIdx fidx : storage.parametric_functions()) {
      parametric[fidx.idx] = true;
    }
    // Bounded summary fixed-point over the call graph: one call edge
    // propagates per sweep, so a chain cannot exceed the function count
    // and the cap only fires on compiler bugs. Firing reports an
    // internal error rather than checking against summaries that
    // never settled.
    const usize cap = storage.functions().size() + 1;
    bool stable = false;
    for (usize sweep = 0; sweep < cap && !stable; ++sweep) {
      stable = true;
      for (ir::FunctionIdx fidx(0); fidx.idx < storage.functions().size();
           ++fidx) {
        if (parametric[fidx.idx] || may_return_loan_[fidx.idx] == 0) {
          // A function that cannot return a loan has no summary to compute,
          // and nothing else the sweep does outlives the function.
          continue;
        }
        const ir::Function& fn = storage.functions()[fidx];
        reset_function(fidx);
        {
          PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(profiler, fn_name(fn),
                                                   "borrow-fn");
          forward(fidx);
        }
        if (update_summary(fidx)) {
          stable = false;
        }
      }
    }
    if (!stable) {
      fail_internal("summaries did not converge within the sweep bound");
      return;
    }
    for (ir::FunctionIdx fidx(0); fidx.idx < storage.functions().size();
         ++fidx) {
      if (failed_) {
        return;
      }
      if (parametric[fidx.idx] || (needs_body_check_[fidx.idx] == 0 &&
                                   may_return_loan_[fidx.idx] == 0)) {
        continue;
      }
      const ir::Function& fn = storage.functions()[fidx];
      reset_function(fidx);
      {
        PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(profiler, fn_name(fn),
                                                 "borrow-fn");
        check_function(fidx);
      }
    }
  }
};

}  // namespace

base::Result<void, diag::Reported> check_borrows(
    const lowering::LoweredPackage& lowered,
    diag::DiagBag& bag,
    ir::SymbolTable& strings,
    debug::Profiler* profiler) {
  const u32 errors = bag.error_count();
  Checker checker{lowered, *lowered.storage, bag, strings, profiler};
  checker.run();
  if (bag.error_count() != errors) {
    return base::make_err(diag::Reported{});
  }
  return base::make_ok();
}

}  // namespace borrow
