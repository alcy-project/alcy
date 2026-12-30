// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Drop elaboration: solve ownership per place over the CFG and place
// each end where the paths still own the value. Lowering
// journals the end sites and the ownership events; this pass reads
// them, computes the state of every place at every point that decides
// an end, and rewrites the function's blocks to carry the ends.

#include "lowering/drop_elaboration.h"

#include <algorithm>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "analyzer/types.h"
#include "diag/span.h"
#include "fpag/base/numeric.h"
#include "i18n/messages.h"
#include "ir/common.h"
#include "ir/function.h"
#include "ir/instruction.h"
#include "ir/instruction_flags.h"
#include "ir/opcode.h"
#include "ir/operand.h"
#include "ir/seq_builder.h"
#include "ir/storage.h"
#include "ir/symbol_table.h"
#include "ir/type.h"
#include "ir/type_display.h"
#include "ir/type_util.h"
#include "lowering/diag_code.h"
#include "lowering/immediate.h"
#include "lowering/lowerer.h"
#include "lowering/lowering.h"

namespace lowering {

namespace {

// A place is a local and a field path from its root.
struct Place {
  u32 local = 0;
  std::vector<u32> path;
};

// Ownership of one place at one point: owned, moved, or a state that
// depends on the path taken (a join of the two, or a loop that carries
// either to the point).
enum class State : u8 { Owned, Moved, Maybe };

State join_state(State a, State b) {
  return a == b ? a : State::Maybe;
}

bool is_prefix(std::span<const u32> prefix, std::span<const u32> of) {
  if (prefix.size() > of.size()) {
    return false;
  }
  for (usize i = 0; i < prefix.size(); ++i) {
    if (prefix[i] != of[i]) {
      return false;
    }
  }
  return true;
}

// The type a path step selects inside `type`, or the error type when the
// step names no child. A struct field and a tuple slot are picked by
// position; an array slot by its index.
ir::TypeIdx step_type(ir::StorageBuilder& builder,
                      std::span<const u32> type_origins,
                      ir::TypeIdx type,
                      u32 step) {
  const auto origin_of = [&](ir::TypeIdx idx) {
    return idx.idx < type_origins.size() &&
                   type_origins[idx.idx] != base::INVALID_IDX
               ? ir::TypeIdx(type_origins[idx.idx])
               : idx;
  };
  const ir::TypeNode& node = builder.types()[origin_of(type)];
  switch (node.tag) {
    case ir::TypeTag::Struct: {
      const ir::StructType& shape = builder.struct_types()[node.as_struct()];
      if (step < shape.fields.size()) {
        return origin_of(shape.fields[step]);
      }
      return builder.error_type();
    }
    case ir::TypeTag::Tuple: {
      const ir::TupleType& shape = builder.tuple_types()[node.as_tuple()];
      if (step < shape.elements.size()) {
        return origin_of(shape.elements[step]);
      }
      return builder.error_type();
    }
    case ir::TypeTag::Array: {
      const ir::ArrayType& shape = builder.array_types()[node.as_array()];
      if (step < shape.count) {
        return origin_of(shape.element);
      }
      return builder.error_type();
    }
    default: return builder.error_type();
  }
}

// One block the pass is building. Blocks are appended as they are
// spawned; `current` names the one being filled.
struct OutBlock {
  ir::BlockIdx block;
  ir::InstrSeq seq;
};

struct Output {
  std::vector<OutBlock> blocks;
  u32 current = 0;
};

// One boundary of a block: an ownership event or an end site, placed by
// the offset and sequence it was recorded at.
struct Point {
  enum class Kind : u8 { Event, Site };
  u32 offset = 0;
  u32 seq = 0;
  Kind kind = Kind::Event;
  u32 index = 0;
};

// One action at one boundary of a block.
struct Action {
  enum class Kind : u8 { Site, Bind, Move, StoreEnd, StoreClear, DropHere };
  u32 offset = 0;
  u32 seq = 0;
  Kind kind = Kind::Site;
  u32 index = 0;
};

// A block's rows in one of the per-block tables sit in a shared arena
// behind this window. A row is a handful of bytes and most blocks hold a
// few, so a vector per block would spend an allocation on every block to
// hold them.
struct Window {
  u32 head = 0;
  u32 len = 0;
};

// Room for the block plus the splits a guarded end makes of it.
constexpr u32 INITIAL_OUT_BLOCKS = 4;

}  // namespace

struct DropWorkingSet::Tables {
  std::vector<Place> places;
  // A place index by local: the head of each local's places, chained
  // through the next column, so a lookup walks one local's places.
  std::vector<u32> place_head;
  std::vector<u32> place_next;
  // The points that can change a place's state, one run per place in
  // (block, offset, seq) order, and the block each point sits in.
  std::vector<u32> place_point_head;
  std::vector<u32> place_point;
  std::vector<u32> place_point_cursor;
  std::vector<u32> point_block;
  std::vector<Point> points;
  std::vector<Window> block_points;
  std::vector<u32> pred_blocks;
  std::vector<Window> preds;
  std::vector<State> in;
  std::vector<State> out;
  std::vector<bool> flag_needed;
  std::vector<ir::RegisterIdx> flag;
  std::vector<Action> action_flat;
  std::vector<Window> actions;
  // The blocks each block's ends are emitted into, kept so their row
  // keeps its capacity from the function before.
  std::vector<Output> outputs;
  // Per-block tallies and write cursors for the tables above, laid out
  // back to back.
  std::vector<u32> tally;
};

DropWorkingSet::DropWorkingSet() : tables_(std::make_unique<Tables>()) {}

DropWorkingSet::~DropWorkingSet() = default;

void Lowerer::reset_locals() {
  locals.clear();
  end_capable.clear();
  end_capable_synced = 0;
}

void Lowerer::record_end(u32 mark, diag::Span span) {
  if (failed || mark >= locals.size()) {
    return;
  }
  // A local whose type cannot end never needs one, and the type's
  // answer does not change, so the question is asked once per local.
  // The sites of one function share the index, and a match body whose
  // bindings hold copy types records nothing per arm instead of
  // walking every binding the function has minted.
  while (end_capable_synced < locals.size()) {
    const ir::TypeIdx type = locals[end_capable_synced].type;
    if (may_end(type)) {
      end_capable.push_back(end_capable_synced);
    }
    ++end_capable_synced;
  }
  const u32 seq = record_seq_++;
  EndSite site;
  site.block = cur_;
  site.offset = streams_[at(cur_)].size();
  site.seq = seq;
  for (auto it = std::lower_bound(end_capable.begin(), end_capable.end(), mark);
       it != end_capable.end(); ++it) {
    site.locals.push_back(*it);
  }
  site.span = span;
  end_sites_.push_back(std::move(site));
}

void Lowerer::record_debug_var(ir::RegisterIdx addr,
                               std::string_view name,
                               ir::TypeIdx type,
                               diag::Span decl,
                               bool is_param) {
  if (name.empty() || !addr.is_valid()) {
    return;
  }
  debug_vars_.push_back(LoweredPackage::DebugVar{addr, type, name, decl,
                                                 is_param, current_scope_});
}

void Lowerer::record_event(OwnershipEvent::Kind kind,
                           u32 local,
                           std::vector<u32> path,
                           diag::Span span) {
  if (failed || local >= locals.size()) {
    return;
  }
  OwnershipEvent event;
  event.kind = kind;
  event.local = local;
  event.path = std::move(path);
  event.block = cur_;
  event.offset = streams_[at(cur_)].size();
  event.seq = record_seq_++;
  event.span = span;
  ownership_.push_back(std::move(event));
}

void Lowerer::emit_drop_glue_call(ir::OperandIdx place,
                                  ir::TypeIdx type,
                                  diag::Span span) {
  // A storage copy calls the glue of the declaration it came from:
  // the lowering interns copies the analyzer's table never measured,
  // and a destructor belongs to the declaration, not to the copy.
  const ir::TypeIdx glue_type = canonical_type(type);
  if (!runs_destructor(type)) {
    return;
  }
  if (glue_type.idx >= pkg.drop_glue.size()) {
    // The glue table is the analyzer's, and a summary type it did not
    // measure may carry a destructor whose body did not cross; skipping
    // the end silently would leak, so the build stops and names what
    // did not cross.
    if (glue_type.idx < summary_drops_.size() &&
        summary_drops_[glue_type.idx] != 0) {
      summary_drop_not_carried(span, glue_type);
    }
    return;
  }
  const analyzer::CheckedModule::DropGlue& glue = pkg.drop_glue[glue_type.idx];
  if (glue.index == base::INVALID_IDX) {
    return;
  }
  const analyzer::CheckedModule& def = pkg.modules[glue.module];
  const analyzer::CheckedModule::MethodInfo& info = def.methods[glue.index];
  const ir::FunctionIdx fn =
      fn_index(glue.module, info.item, info.name, info.params, info.ret,
               generic_inst_index(info.self_type), {}, ir::SymbolKind::Method,
               /*extra_generics=*/{}, info.self_type);
  if (!fn.is_valid() || failed) {
    return;
  }
  const ir::RegisterIdx value = emit(ir::Opcode::Load, type, {place});
  emit_void(ir::Opcode::Call,
            {builder.operand(ir::Operand::from_function(
                 fn, builder.primitive(ir::TypeTag::Function))),
             to_operand(value, type)});
}

void Lowerer::emit_collected_drop(ir::OperandIdx tuple_place,
                                  std::span<const ir::TypeIdx> arg_types,
                                  diag::Span span) {
  for (usize i = 0; i < arg_types.size() && !failed; ++i) {
    const ir::TypeIdx type = arg_types[i];
    const ir::TypeTag tag = tag_of(type);
    if (tag == ir::TypeTag::Void || tag == ir::TypeTag::Error ||
        !may_end(type)) {
      continue;
    }
    const ir::RegisterIdx field =
        emit(ir::Opcode::GetElementPtr, type,
             {tuple_place, zero_i32, index_operand(static_cast<u32>(i))});
    if (ir::type_names_param(builder.state(), type)) {
      emit_void(ir::Opcode::Drop, {to_operand(field, type)});
      emit_void(ir::Opcode::ParametricDrop, {to_operand(field, type)}, {},
                type);
      continue;
    }
    emit_drop_glue_call(to_operand(field, type), type, span);
  }
}

void Lowerer::record_place_end(OwnershipEvent::Kind kind,
                               ir::OperandIdx place,
                               ir::TypeIdx type,
                               diag::Span span,
                               ir::BlockIdx block) {
  if (failed) {
    return;
  }
  OwnershipEvent event;
  event.kind = kind;
  event.place = place;
  event.place_type = type;
  // A discarded binding is spent; a value behind a reference or a
  // container's element is not this function's place to retire.
  const ir::Operand& operand = builder.state().operands[place.idx];
  if (operand.is<ir::RegisterIdx>()) {
    u32 local = 0;
    std::vector<u32> path;
    if (place_of_register(operand.as_register().idx, local, path)) {
      event.local = local;
      event.path = std::move(path);
    }
  }
  event.block = block;
  event.offset = streams_[at(block)].size();
  event.seq = record_seq_++;
  event.span = span;
  ownership_.push_back(std::move(event));
}

void Lowerer::record_drop_in_place(ir::OperandIdx place,
                                   ir::TypeIdx type,
                                   diag::Span span) {
  record_place_end(OwnershipEvent::Kind::DropInPlace, place, type, span, cur_);
}

void Lowerer::record_discard(ir::OperandIdx place,
                             ir::TypeIdx type,
                             diag::Span span,
                             ir::BlockIdx block) {
  record_place_end(OwnershipEvent::Kind::Discard, place, type, span, block);
}

void Lowerer::record_store_element(ir::OperandIdx place,
                                   ir::TypeIdx type,
                                   u32 root,
                                   diag::Span span) {
  if (failed) {
    return;
  }
  OwnershipEvent event;
  event.kind = OwnershipEvent::Kind::StoreElement;
  event.place = place;
  event.place_type = type;
  // The root is the local the store writes into, when the address came
  // from one: the pass consults its state before ending what the store
  // replaces.
  event.local = root;
  event.block = cur_;
  event.offset = streams_[at(cur_)].size();
  event.seq = record_seq_++;
  event.span = span;
  ownership_.push_back(std::move(event));
}

namespace {

// The drop pass as one unit: the journals lowering recorded, the
// streams it rewrites, and the caller's facilities, none of them
// reached through the lowerer.
class DropElaborator {
 public:
  DropElaborator(const DropElaborationInputs& inputs,
                 DropWorkingSet::Tables& tables)
      : drops_(inputs.needs_drop, inputs.builder, inputs.type_origins),
        not_movable(inputs.not_movable),
        summary_drops(inputs.summary_drops),
        drop_glue(inputs.drop_glue),
        builder(inputs.builder),
        bag(inputs.bag),
        strings(inputs.strings),
        locals(inputs.locals),
        end_exempt_(inputs.end_exempt),
        ownership_(inputs.ownership),
        end_sites_(inputs.end_sites),
        instr_spans_(inputs.instr_spans),
        instr_traces_(inputs.instr_traces),
        streams_(inputs.streams),
        fn_blocks_(inputs.blocks),
        tables_(tables),
        base_(inputs.base),
        type_origins_(inputs.type_origins),
        size_one(inputs.size_one),
        zero_i32(inputs.zero_i32),
        drop_method_(inputs.drop_method),
        reserve_block_(inputs.reserve_block) {}

  void run();
  // Predecessors, from each block's terminator, in the same arena shape
  // the point tables use: a tally per block, then the fills at their
  // windows. The caller hands the tally and the write cursor columns.
  void build_predecessors(u32 block_count,
                          std::span<u32> preds_per_block,
                          std::span<u32> write_cursor);
  // Fills the place-to-point index: for every place, the points that can
  // change its state, in (block, offset, seq) order.
  void build_place_points(std::span<const u32> place_head,
                          std::span<const u32> place_next,
                          u32 place_count);
  ir::RegisterIdx pass_emit(ir::InstrSeq& seq,
                            ir::Opcode op,
                            ir::TypeIdx type,
                            const std::vector<ir::OperandIdx>& ops,
                            diag::Span span);
  void pass_emit_void(ir::InstrSeq& seq,
                      ir::Opcode op,
                      const std::vector<ir::OperandIdx>& ops,
                      diag::Span span,
                      ir::TypeIdx measure = ir::TypeIdx::invalid(),
                      ir::InstructionFlags flags = {});
  void pass_copy(ir::InstrSeq& seq, ir::InstructionIdx idx);

 private:
  [[nodiscard]] ir::RegisterIdx claim_reg() const {
    return ir::RegisterIdx(static_cast<u32>(builder.state().registers.size()));
  }
  [[nodiscard]] ir::OperandIdx to_operand(ir::RegisterIdx reg,
                                          ir::TypeIdx type) const {
    return builder.operand(ir::Operand::from_register(reg, type));
  }
  [[nodiscard]] ir::OperandIdx to_operand(ir::ImmutableIdx imm,
                                          ir::TypeIdx type) const {
    return builder.operand(ir::Operand::from_immutable(imm, type));
  }
  [[nodiscard]] bool runs_destructor(ir::TypeIdx type) const {
    return drops_.runs(type);
  }
  [[nodiscard]] bool movable(ir::TypeIdx type) const {
    return ir::is_movable_type(
        builder.state(), type, not_movable,
        [this](ir::TypeIdx idx) { return canonical_type(idx); });
  }
  [[nodiscard]] ir::BlockIdx reserve_block() { return reserve_block_(); }
  [[nodiscard]] usize at(ir::BlockIdx block) const { return block.idx - base_; }
  [[nodiscard]] ir::TypeTag tag_of(ir::TypeIdx idx) const {
    return builder.state().types[idx].tag;
  }
  [[nodiscard]] ir::TypeIdx canonical_type(ir::TypeIdx type) const {
    return canonical_origin(type_origins_, type);
  }
  [[nodiscard]] ir::TypeIdx usize_type() const {
    return builder.primitive(ir::TypeTag::Usize);
  }
  [[nodiscard]] ir::TypeIdxRange variant_fields(ir::TypeIdx enum_type,
                                                u32 variant) const {
    const ir::EnumType& enum_ty =
        builder.state().enum_types[builder.state().types[enum_type].as_enum()];
    const u32 at = enum_ty.variants.head().idx + variant;
    return builder.state()
        .enum_variant_types[ir::EnumVariantTypeIdx(at)]
        .fields;
  }
  [[nodiscard]] ir::OperandIdx imm_from_u64(ir::TypeTag tag,
                                            ir::TypeIdx type,
                                            u64 value) const {
    return lowering::imm_from_u64(builder, tag, type, value);
  }
  [[nodiscard]] ir::OperandIdx index_operand(u32 index) const {
    return imm_from_u64(ir::TypeTag::I32, builder.primitive(ir::TypeTag::I32),
                        index);
  }
  [[nodiscard]] ir::OperandIdx bool_operand(bool value) const {
    return imm_from_u64(ir::TypeTag::I1, builder.primitive(ir::TypeTag::I1),
                        value ? 1 : 0);
  }
  [[nodiscard]] ir::TypeIdx type_at_path(ir::TypeIdx type,
                                         std::span<const u32> path) const {
    return lowering::type_at_path(builder, type_origins_, type, path);
  }
  [[nodiscard]] ir::FunctionIdx drop_method(u32 module, u32 method) const {
    return drop_method_(module, method);
  }
  // A construct the pass cannot lower: the detail names it, and the
  // build stops where the bag is read.
  void internal(diag::Span span, std::string_view what) {
    emit_internal_error(bag, span, what);
  }
  // Whether ending a value of the type can run code.
  [[nodiscard]] bool may_end(ir::TypeIdx type) const {
    return drops_.runs(type) || ir::type_names_param(builder.state(), type);
  }
  // The state of a place at one point, as the dataflow solved it.
  using StateAt =
      std::function<State(u32, const std::vector<u32>&, u32, u32, u32)>;
  [[nodiscard]] u32 place_index(u32 local, const std::vector<u32>& path) const;
  // Marks every destructible place under (local, path) that a decision
  // point sees as maybe, recursively: a place a later path may have
  // moved needs its own run-time flag.
  void mark_maybe(const StateAt& state_at,
                  u32 local,
                  const std::vector<u32>& path,
                  ir::TypeIdx type,
                  u32 block,
                  u32 offset,
                  u32 seq);

  DestructorQuery drops_;
  const std::vector<u8>& not_movable;
  std::span<const u8> summary_drops;
  std::span<const analyzer::CheckedModule::DropGlue> drop_glue;
  ir::StorageBuilder& builder;
  diag::DiagBag& bag;
  const ir::SymbolTable& strings;
  std::span<const Local> locals;
  u32 end_exempt_ = base::INVALID_IDX;
  // A destructor's receiver ends from its own body alone.
  // Every other place ends whole, named or not: a field reached
  // through an ordinary value is a value of its own, with its own
  // destructor to run.
  bool end_exempt(u32 local, bool root) const {
    return root && end_exempt_ != base::INVALID_IDX && local == end_exempt_;
  }
  std::span<const OwnershipEvent> ownership_;
  std::span<const EndSite> end_sites_;
  std::vector<diag::Span>& instr_spans_;
  std::vector<u32>& instr_traces_;
  std::vector<ir::InstrSeq>& streams_;
  std::vector<ir::BlockIdx>& fn_blocks_;
  DropWorkingSet::Tables& tables_;
  u32 base_ = 0;
  const std::vector<u32>& type_origins_;
  ir::OperandIdx size_one = ir::OperandIdx(0);
  ir::OperandIdx zero_i32 = ir::OperandIdx(0);
  std::function<ir::FunctionIdx(u32, u32)> drop_method_;
  std::function<ir::BlockIdx()> reserve_block_;
};

}  // namespace

ir::RegisterIdx DropElaborator::pass_emit(
    ir::InstrSeq& seq,
    ir::Opcode op,
    ir::TypeIdx type,
    const std::vector<ir::OperandIdx>& ops,
    diag::Span span) {
  const ir::RegisterIdx dst = claim_reg();
  const ir::OperandIdx head =
      ir::OperandIdx(static_cast<u32>(builder.state().operands.size()));
  for (ir::OperandIdx op_idx : ops) {
    builder.operand(ir::Operand(builder.state().operands[op_idx.idx]));
  }
  const ir::InstructionIdx instr =
      builder.instr({.op = op,
                     .flags = {},
                     .dst = dst,
                     .measure = ir::TypeIdx::invalid(),
                     .operands = {head, static_cast<u32>(ops.size())}});
  builder.reg({.type = type, .def_idx = instr});
  seq.push(instr);
  instr_spans_.push_back(span);
  instr_traces_.push_back(LoweredPackage::NO_SPECIALIZATION_TRACE);
  return dst;
}

void DropElaborator::pass_emit_void(ir::InstrSeq& seq,
                                    ir::Opcode op,
                                    const std::vector<ir::OperandIdx>& ops,
                                    diag::Span span,
                                    ir::TypeIdx measure,
                                    ir::InstructionFlags flags) {
  const ir::OperandIdx head =
      ir::OperandIdx(static_cast<u32>(builder.state().operands.size()));
  for (ir::OperandIdx op_idx : ops) {
    builder.operand(ir::Operand(builder.state().operands[op_idx.idx]));
  }
  const ir::InstructionIdx instr =
      builder.instr({.op = op,
                     .flags = flags,
                     .dst = ir::RegisterIdx(base::INVALID_IDX),
                     .measure = measure,
                     .operands = {head, static_cast<u32>(ops.size())}});
  seq.push(instr);
  instr_spans_.push_back(span);
  instr_traces_.push_back(LoweredPackage::NO_SPECIALIZATION_TRACE);
}

void DropElaborator::pass_copy(ir::InstrSeq& seq, ir::InstructionIdx idx) {
  const ir::Instruction& old = builder.state().instrs[idx.idx];
  const ir::InstructionIdx copy = builder.instr({.op = old.op,
                                                 .flags = old.flags,
                                                 .dst = old.dst,
                                                 .measure = old.measure,
                                                 .operands = old.operands});
  seq.push(copy);
  instr_spans_.push_back(instr_spans_[idx.idx]);
  instr_traces_.push_back(instr_traces_[idx.idx]);
}

u32 DropElaborator::place_index(u32 local, const std::vector<u32>& path) const {
  for (u32 i = 0; i < static_cast<u32>(tables_.places.size()); ++i) {
    if (tables_.places[i].local == local && tables_.places[i].path == path) {
      return i;
    }
  }
  return base::INVALID_IDX;
}

void DropElaborator::mark_maybe(const StateAt& state_at,
                                u32 local,
                                const std::vector<u32>& path,
                                ir::TypeIdx type,
                                u32 block,
                                u32 offset,
                                u32 seq) {
  const State state = state_at(local, path, block, offset, seq);
  if (state == State::Moved) {
    return;
  }
  if (state == State::Maybe) {
    const u32 pi = place_index(local, path);
    if (pi != base::INVALID_IDX) {
      tables_.flag_needed[pi] = true;
    }
  }
  const ir::TypeNode& node = builder.types()[type];
  u32 children = 0;
  if (node.tag == ir::TypeTag::Struct) {
    children = builder.struct_types()[node.as_struct()].fields.size();
  } else if (node.tag == ir::TypeTag::Tuple) {
    children = builder.tuple_types()[node.as_tuple()].elements.size();
  }
  for (u32 i = 0; i < children; ++i) {
    std::vector<u32> child = path;
    child.push_back(i);
    mark_maybe(state_at, local, child,
               step_type(builder, type_origins_, type, i), block, offset, seq);
  }
  if (node.tag == ir::TypeTag::Array) {
    // Only elements an ownership event names can be moved. Walking the
    // array's length here would make one moved element cost the whole
    // array's size in place states and flags.
    std::vector<u32> indices;
    for (const Place& place : tables_.places) {
      if (place.local != local || place.path.size() <= path.size() ||
          !is_prefix(path, place.path)) {
        continue;
      }
      const u32 index = place.path[path.size()];
      if (std::find(indices.begin(), indices.end(), index) == indices.end()) {
        indices.push_back(index);
      }
    }
    for (const u32 index : indices) {
      std::vector<u32> child = path;
      child.push_back(index);
      mark_maybe(state_at, local, child,
                 step_type(builder, type_origins_, type, index), block, offset,
                 seq);
    }
  }
  // An enum payload is a place a path can move out, so its state is
  // asked for by the variant and field the path names.
  if (node.tag == ir::TypeTag::Enum) {
    const ir::EnumType& shape = builder.enum_types()[node.as_enum()];
    for (u32 v = 0; v < shape.variants.size(); ++v) {
      const ir::TypeIdxRange fields = variant_fields(type, v);
      for (u32 fi = 0; fi < fields.size(); ++fi) {
        if (!may_end(fields[fi])) {
          continue;
        }
        std::vector<u32> child = path;
        child.push_back(v);
        child.push_back(fi);
        mark_maybe(state_at, local, child, fields[fi], block, offset, seq);
      }
    }
  }
}

void DropElaborator::build_place_points(std::span<const u32> place_head,
                                        std::span<const u32> place_next,
                                        u32 place_count) {
  const std::vector<Place>& places = tables_.places;
  const std::vector<Point>& points = tables_.points;
  const std::span<const OwnershipEvent> events = ownership_;
  const std::span<const EndSite> sites = end_sites_;
  std::vector<u32>& head = tables_.place_point_head;
  std::vector<u32>& flat = tables_.place_point;
  std::vector<u32>& cursor = tables_.place_point_cursor;

  const auto for_each_place = [&](u32 local, auto&& visit) {
    for (u32 i = place_head[local]; i != base::INVALID_IDX; i = place_next[i]) {
      visit(i);
    }
  };
  const auto point_places = [&](const Point& point, auto&& visit) {
    if (point.kind == Point::Kind::Event) {
      const OwnershipEvent& event = events[point.index];
      if (event.local == base::INVALID_IDX) {
        return;
      }
      for_each_place(event.local, [&](u32 pi) {
        if (is_prefix(event.path, places[pi].path)) {
          visit(pi);
        }
      });
      return;
    }
    for (u32 local : sites[point.index].locals) {
      for_each_place(local, visit);
    }
  };

  head.assign(static_cast<usize>(place_count) + 1, 0);
  for (const Point& point : points) {
    point_places(point, [&](u32 pi) { ++head[pi + 1]; });
  }
  for (u32 pi = 0; pi < place_count; ++pi) {
    head[pi + 1] += head[pi];
  }
  flat.resize(head[place_count]);
  cursor.assign(head.begin(), head.end() - 1);
  for (u32 i = 0; i < points.size(); ++i) {
    point_places(points[i], [&](u32 pi) { flat[cursor[pi]++] = i; });
  }
}

void DropElaborator::build_predecessors(u32 block_count,
                                        std::span<u32> preds_per_block,
                                        std::span<u32> write_cursor) {
  std::vector<u32>& pred_blocks = tables_.pred_blocks;
  pred_blocks.clear();
  std::vector<Window>& preds = tables_.preds;
  preds.assign(block_count, Window{});
  for (u32 b = 0; b < block_count; ++b) {
    const base::IdxRange<ir::InstructionIdx> range = streams_[b].finish();
    if (range.size() == 0) {
      continue;
    }
    const ir::InstructionIdx last = range[range.size() - 1];
    for (ir::OperandIdx o : builder.state().instrs[last.idx].operands) {
      const ir::Operand& operand = builder.state().operands[o.idx];
      if (operand.is<ir::BlockIdx>()) {
        const u32 target = at(operand.as_block());
        if (target < block_count) {
          ++preds_per_block[target];
        }
      }
    }
  }
  u32 head = 0;
  for (u32 b = 0; b < block_count; ++b) {
    preds[b] = Window{head, preds_per_block[b]};
    head += preds_per_block[b];
  }
  pred_blocks.resize(head);
  for (u32 b = 0; b < block_count; ++b) {
    write_cursor[b] = preds[b].head;
  }
  for (u32 b = 0; b < block_count; ++b) {
    const base::IdxRange<ir::InstructionIdx> range = streams_[b].finish();
    if (range.size() == 0) {
      continue;
    }
    const ir::InstructionIdx last = range[range.size() - 1];
    for (ir::OperandIdx o : builder.state().instrs[last.idx].operands) {
      const ir::Operand& operand = builder.state().operands[o.idx];
      if (operand.is<ir::BlockIdx>()) {
        const u32 target = at(operand.as_block());
        if (target < block_count) {
          pred_blocks[write_cursor[target]++] = b;
        }
      }
    }
  }
}

void DropElaborator::run() {
  if (ownership_.empty() && end_sites_.empty()) {
    return;
  }

  // Everything this pass emits is a guard, a flag or a call for a value whose
  // type runs a destructor, so a function whose places are all copy types has
  // nothing to place.
  bool has_end = false;
  for (const EndSite& site : end_sites_) {
    for (u32 local : site.locals) {
      has_end = has_end || may_end(locals[local].type);
    }
  }
  for (const OwnershipEvent& event : ownership_) {
    if (has_end) {
      break;
    }
    const bool ends = event.kind == OwnershipEvent::Kind::StoreElement ||
                      event.kind == OwnershipEvent::Kind::DropInPlace ||
                      event.kind == OwnershipEvent::Kind::Discard;
    if (ends) {
      has_end = may_end(event.place_type);
    } else if (event.kind == OwnershipEvent::Kind::Store) {
      has_end = may_end(type_at_path(locals[event.local].type, event.path));
    }
  }
  if (!has_end) {
    return;
  }

  // Places: every (local, path) an event names, and the root of every
  // local an end site names. Filled once from empty, so the table is sized
  // up front rather than regrown a place at a time.
  usize site_locals = 0;
  for (const EndSite& site : end_sites_) {
    site_locals += site.locals.size();
  }
  std::vector<Place>& places = tables_.places;
  places.clear();
  places.reserve(ownership_.size() + site_locals);
  std::vector<u32>& place_head = tables_.place_head;
  place_head.assign(locals.size(), base::INVALID_IDX);
  std::vector<u32>& place_next = tables_.place_next;
  place_next.clear();
  place_next.reserve(places.capacity());
  auto place_of = [&](u32 local, const std::vector<u32>& path) -> u32 {
    for (u32 i = place_head[local]; i != base::INVALID_IDX; i = place_next[i]) {
      if (places[i].path == path) {
        return i;
      }
    }
    places.push_back(Place{local, path});
    place_next.push_back(place_head[local]);
    place_head[local] = static_cast<u32>(places.size() - 1);
    return static_cast<u32>(places.size() - 1);
  };
  for (const OwnershipEvent& event : ownership_) {
    // A place a drop ends is tracked like any other: the owner's own
    // drop still has to skip it. Only an untracked value (a temporary,
    // an element) names no local to hold the state.
    if (event.local == base::INVALID_IDX) {
      continue;
    }
    place_of(event.local, event.path);
  }
  for (const EndSite& site : end_sites_) {
    for (u32 local : site.locals) {
      place_of(local, {});
    }
  }
  const u32 place_count = static_cast<u32>(places.size());
  // The chain is built newest first. Re-linking it oldest first puts a
  // local's places in the order a scan of the whole table walks them.
  std::fill(place_head.begin(), place_head.end(), base::INVALID_IDX);
  for (u32 pi = place_count; pi-- > 0;) {
    const u32 local = places[pi].local;
    place_next[pi] = place_head[local];
    place_head[local] = pi;
  }

  // Blocks in lowering order, with their events and end sites in
  // (offset, seq) order. A site is a move: the end consumes the value,
  // so a later site sees it moved.
  const u32 block_count = static_cast<u32>(fn_blocks_.size());
  // Every table below is sized by a counting pass and then filled at its
  // final position, which takes a tally and a write cursor per block. They
  // share one buffer, three columns per table, whose capacity survives
  // across functions.
  tables_.tally.assign(static_cast<usize>(8) * block_count, 0);
  const auto column = [&](u32 index) {
    return std::span<u32>(tables_.tally)
        .subspan(static_cast<usize>(index) * block_count, block_count);
  };
  std::vector<Point>& points = tables_.points;
  points.clear();
  std::vector<u32>& point_block = tables_.point_block;
  std::vector<Window>& block_points = tables_.block_points;
  block_points.assign(block_count, Window{});
  {
    const std::span<u32> events = column(0);
    const std::span<u32> sites = column(1);
    const std::span<u32> cursor = column(2);
    for (const OwnershipEvent& event : ownership_) {
      ++events[at(event.block)];
    }
    for (const EndSite& site : end_sites_) {
      ++sites[at(site.block)];
    }
    u32 head = 0;
    for (u32 b = 0; b < block_count; ++b) {
      const u32 len = events[b] + sites[b];
      block_points[b] = Window{head, len};
      head += len;
    }
    points.resize(head);
    // A block's events come before its sites, in the order the events and
    // the sites were recorded.
    for (u32 b = 0; b < block_count; ++b) {
      cursor[b] = block_points[b].head;
    }
    point_block.resize(head);
    for (u32 i = 0; i < ownership_.size(); ++i) {
      const OwnershipEvent& event = ownership_[i];
      const u32 b = at(event.block);
      point_block[cursor[b]] = b;
      points[cursor[b]++] =
          Point{event.offset, event.seq, Point::Kind::Event, i};
    }
    for (u32 b = 0; b < block_count; ++b) {
      cursor[b] = block_points[b].head + events[b];
    }
    for (u32 i = 0; i < end_sites_.size(); ++i) {
      const EndSite& site = end_sites_[i];
      const u32 b = at(site.block);
      point_block[cursor[b]] = b;
      points[cursor[b]++] = Point{site.offset, site.seq, Point::Kind::Site, i};
    }
  }
  for (const Window window : block_points) {
    std::sort(points.begin() + window.head,
              points.begin() + window.head + window.len,
              [](const Point& a, const Point& b) {
                if (a.offset != b.offset) {
                  return a.offset < b.offset;
                }
                return a.seq < b.seq;
              });
  }

  // Predecessors, from each block's terminator, in the same arena shape.
  build_predecessors(block_count, column(3), column(4));

  build_place_points(place_head, place_next, place_count);
  const std::vector<u32>& place_point_head = tables_.place_point_head;
  const std::vector<u32>& place_point = tables_.place_point;

  auto applies = [&](const Place& place, const OwnershipEvent& event) {
    return event.local == place.local && is_prefix(event.path, place.path);
  };
  auto step = [&](State state, const OwnershipEvent& event) {
    switch (event.kind) {
      case OwnershipEvent::Kind::Bind:
      case OwnershipEvent::Kind::Store: return State::Owned;
      case OwnershipEvent::Kind::Move: return State::Moved;
      case OwnershipEvent::Kind::StoreElement:
      case OwnershipEvent::Kind::DropInPlace:
      case OwnershipEvent::Kind::Discard: return state;
    }
    return state;
  };
  auto step_point = [&](State state, const Point& point, const Place& place) {
    if (point.kind == Point::Kind::Event) {
      const OwnershipEvent& event = ownership_[point.index];
      if (event.kind == OwnershipEvent::Kind::DropInPlace ||
          event.kind == OwnershipEvent::Kind::Discard) {
        // A discarded binding is spent; a value behind a reference or a
        // container's element names no tracked place.
        if (event.local == base::INVALID_IDX) {
          return state;
        }
        return applies(place, event) ? State::Moved : state;
      }
      return applies(place, event) ? step(state, event) : state;
    }
    // Ending a value consumes it, so a site is a move for every local
    // it names.
    const EndSite& site = end_sites_[point.index];
    for (u32 local : site.locals) {
      if (local == place.local) {
        return State::Moved;
      }
    }
    return state;
  };

  // Forward dataflow per place: in-states join the predecessors'
  // out-states, and the block's events carry the state forward. A row is
  // a byte per block, so the matrices are held flat: a vector per place
  // would spend an allocation on every place to hold a few bytes.
  std::vector<State>& in = tables_.in;
  std::vector<State>& out = tables_.out;
  in.assign(static_cast<usize>(place_count) * block_count, State::Moved);
  out.assign(static_cast<usize>(place_count) * block_count, State::Moved);
  const auto row = [block_count](u32 pi, u32 b) -> usize {
    return static_cast<usize>(pi) * block_count + b;
  };
  for (u32 pi = 0; pi < place_count; ++pi) {
    const Place& place = places[pi];
    const u32 own_head = place_point_head[pi];
    const u32 own_end = place_point_head[pi + 1];
    bool changed = true;
    u32 rounds = 0;
    while (changed && rounds <= block_count + 1) {
      changed = false;
      ++rounds;
      u32 own = own_head;
      for (u32 b = 0; b < block_count; ++b) {
        while (own < own_end && point_block[place_point[own]] < b) {
          ++own;
        }
        State state = State::Moved;
        const Window pred_window = tables_.preds[b];
        if (pred_window.len != 0) {
          const u32 first = tables_.pred_blocks[pred_window.head];
          state = out[row(pi, first)];
          for (u32 k = 1; k < pred_window.len; ++k) {
            state = join_state(
                state, out[row(pi, tables_.pred_blocks[pred_window.head + k])]);
          }
        }
        if (state != in[row(pi, b)]) {
          in[row(pi, b)] = state;
          changed = true;
        }
        State after = state;
        for (u32 k = own; k < own_end && point_block[place_point[k]] == b;
             ++k) {
          after = step_point(after, points[place_point[k]], place);
        }
        if (after != out[row(pi, b)]) {
          out[row(pi, b)] = after;
          changed = true;
        }
      }
    }
  }

  auto place_index = [&](u32 local, const std::vector<u32>& path) -> u32 {
    for (u32 i = place_head[local]; i != base::INVALID_IDX; i = place_next[i]) {
      if (places[i].path == path) {
        return i;
      }
    }
    return base::INVALID_IDX;
  };
  auto state_at = [&](u32 local, const std::vector<u32>& path, u32 block,
                      u32 offset, u32 seq) -> State {
    const u32 pi = place_index(local, path);
    if (pi == base::INVALID_IDX) {
      return State::Owned;
    }
    State state = in[row(pi, block)];
    const u32 own_head = place_point_head[pi];
    const u32 own_end = place_point_head[pi + 1];
    u32 own = own_head;
    while (own < own_end && point_block[place_point[own]] < block) {
      ++own;
    }
    for (; own < own_end; ++own) {
      const u32 point_at = place_point[own];
      if (point_block[point_at] != block) {
        break;
      }
      const Point& point = points[point_at];
      if (point.offset > offset ||
          (point.offset == offset && point.seq >= seq)) {
        break;
      }
      state = step_point(state, point, places[pi]);
    }
    return state;
  };

  // A place needs a run-time flag when a decision point sees it as
  // maybe. Decisions are the end sites and the ends a store places over
  // the value it replaces. Flags are created where the place binds,
  // which always precedes every use of it in lowering order.
  const ir::TypeIdx i1 = builder.primitive(ir::TypeTag::I1);
  std::vector<bool>& flag_needed = tables_.flag_needed;
  std::vector<ir::RegisterIdx>& flag = tables_.flag;
  flag_needed.assign(place_count, false);
  flag.assign(place_count, ir::RegisterIdx(base::INVALID_IDX));
  const StateAt state_at_fn = state_at;
  for (const EndSite& site : end_sites_) {
    for (u32 local : site.locals) {
      if (!may_end(locals[local].type)) {
        continue;
      }
      mark_maybe(state_at_fn, local, {}, locals[local].type, at(site.block),
                 site.offset, site.seq);
    }
  }
  for (const OwnershipEvent& event : ownership_) {
    if (event.kind != OwnershipEvent::Kind::Store) {
      continue;
    }
    const Local& local = locals[event.local];
    const ir::TypeIdx type = type_at_path(local.type, event.path);
    if (!may_end(type)) {
      continue;
    }
    mark_maybe(state_at_fn, event.local, event.path, type, at(event.block),
               event.offset - 1, event.seq);
  }

  // Emit the ends. Each block rebuilds its instruction list with the
  // actions that land on it; a guarded end splits the block into the
  // test, the drop, and the continuation.
  auto seq_of = [&](Output& out) -> ir::InstrSeq& {
    return out.blocks[out.current].seq;
  };
  auto spawn = [&](Output& out) -> u32 {
    const ir::BlockIdx block = reserve_block();
    out.blocks.push_back(OutBlock{block, ir::InstrSeq{}});
    return static_cast<u32>(out.blocks.size() - 1);
  };
  const ir::TypeIdx void_ty = builder.primitive(ir::TypeTag::Void);
  auto emit_guard = [&](Output& out, ir::RegisterIdx reg, diag::Span span,
                        const std::function<void(Output&)>& body) {
    const ir::RegisterIdx loaded = pass_emit(seq_of(out), ir::Opcode::Load, i1,
                                             {to_operand(reg, i1)}, span);
    const u32 drop_index = spawn(out);
    const u32 after_index = spawn(out);
    pass_emit_void(seq_of(out), ir::Opcode::CondBr,
                   {to_operand(loaded, i1),
                    builder.operand(ir::Operand::from_block(
                        out.blocks[after_index].block, void_ty)),
                    builder.operand(ir::Operand::from_block(
                        out.blocks[drop_index].block, void_ty))},
                   span);
    out.current = drop_index;
    body(out);
    // The guarded end spends the value, so the flag latches: a later
    // guard for the same place reads the latch and skips an end that
    // would read what this one retired.
    pass_emit_void(seq_of(out), ir::Opcode::Store,
                   {bool_operand(true), to_operand(reg, i1)}, span);
    pass_emit_void(seq_of(out), ir::Opcode::Br,
                   {builder.operand(ir::Operand::from_block(
                       out.blocks[after_index].block, void_ty))},
                   span);
    out.current = after_index;
  };

  // The end of `place`, which the walk reached knowing it is owned on
  // the path that arrives here. Children a path moved are skipped; a
  // child a path may have moved is ended behind its own flag.
  std::function<void(
      Output&, u32, const std::vector<u32>&, ir::TypeIdx, ir::OperandIdx,
      const std::function<State(const std::vector<u32>&)>&, diag::Span)>
      emit_end;
  emit_end = [&](Output& out, u32 local, const std::vector<u32>& path,
                 ir::TypeIdx type, ir::OperandIdx place,
                 const std::function<State(const std::vector<u32>&)>& state_of,
                 diag::Span span) {
    if (!may_end(type) || end_exempt(local, path.empty())) {
      return;
    }
    // The end of a type a parameter reaches is the substitution's to
    // decide: the specialization rewrites it into the concrete walk,
    // where the destructor and the fields it holds are known. A view
    // owns nothing under every substitution, so it stays local. The
    // place may be an address (an explicit end), so the type rides on
    // the instruction.
    const ir::TypeTag tag = tag_of(type);
    const bool compound = tag == ir::TypeTag::Struct ||
                          tag == ir::TypeTag::Tuple ||
                          tag == ir::TypeTag::Array || tag == ir::TypeTag::Enum;
    if (tag == ir::TypeTag::Param ||
        (compound && ir::type_names_param(builder.state(), type))) {
      // The take is the parametric body's; the record only waits for
      // the substitution to say what the end is.
      pass_emit_void(seq_of(out), ir::Opcode::Drop, {place}, span);
      ir::InstructionFlags flags;
      flags.end_moved = local < locals.size();
      pass_emit_void(seq_of(out), ir::Opcode::ParametricDrop, {place}, span,
                     type, flags);
      return;
    }
    if (!runs_destructor(type)) {
      return;
    }
    // Take the place before the end reads it: the tag load and the
    // element addresses below name the place itself, so a marker after
    // them leaves the borrow checker reading what the end is taking
    pass_emit_void(seq_of(out), ir::Opcode::Drop, {place}, span);
    // A place may arrive byte-addressed: a payload field's address is
    // the area's byte pointer, and the projections below index the
    // type's own layout. Relabel the pointer with the type when the
    // register's label is not already the type's; the cast is the
    // identity on the value.
    ir::OperandIdx end_place = place;
    const ir::Operand& place_operand = builder.state().operands[place.idx];
    if (place_operand.is<ir::RegisterIdx>()) {
      const ir::RegisterIdx place_reg = place_operand.as_register();
      const ir::TypeIdx labeled = builder.state().registers[place_reg].type;
      if (labeled.idx != type.idx) {
        const ir::TypeTag tag = builder.types()[type].tag;
        if (tag == ir::TypeTag::Struct || tag == ir::TypeTag::Tuple ||
            tag == ir::TypeTag::Array || tag == ir::TypeTag::Enum) {
          const ir::RegisterIdx relabeled =
              pass_emit(seq_of(out), ir::Opcode::TypeCast, type, {place}, span);
          end_place = to_operand(relabeled, type);
        }
      }
    }
    // The same origin rule the collected call follows: a copy's
    // glue is the one the declaration it came from measured.
    const ir::TypeIdx glue_type = canonical_type(type);
    if (glue_type.idx >= drop_glue.size() &&
        glue_type.idx < summary_drops.size() &&
        summary_drops[glue_type.idx] != 0) {
      // The destructor's body did not cross with the type; the field
      // walk alone would leak what it owned, so the build stops and
      // names the type.
      emit_summary_drop_not_carried(bag, builder.state(), strings, span,
                                    glue_type);
      return;
    }
    if (glue_type.idx < drop_glue.size()) {
      const analyzer::CheckedModule::DropGlue& glue = drop_glue[glue_type.idx];
      if (glue.index != base::INVALID_IDX) {
        const ir::FunctionIdx fn = drop_method(glue.module, glue.index);
        if (!fn.is_valid()) {
          return;
        }
        const ir::RegisterIdx value =
            pass_emit(seq_of(out), ir::Opcode::Load, type, {place}, span);
        // A binding's end marks the place moved; an explicit end does
        // not, because the reference names a value borrow should not
        // retire for the rest of the buffer. An unmovable value is
        // never moved, so its end only ends.
        if (local < locals.size() && movable(type)) {
          pass_emit_void(seq_of(out), ir::Opcode::Move, {place}, span);
        }
        pass_emit_void(seq_of(out), ir::Opcode::Call,
                       {builder.operand(ir::Operand::from_function(
                            fn, builder.primitive(ir::TypeTag::Function))),
                        to_operand(value, type)},
                       span);
        return;
      }
    }
    const ir::TypeNode& node = builder.types()[type];
    if (node.tag == ir::TypeTag::Enum) {
      // The discriminant selects the live variant; only that variant's
      // destructible fields are there to end.
      const ir::EnumType& shape = builder.enum_types()[node.as_enum()];
      const ir::TypeIdx i32_ty = builder.primitive(ir::TypeTag::I32);
      // The discriminant answers which variant is live, however the
      // representation spells it ; the tag read is the same
      // semantic operation the lowering emits.
      const ir::RegisterIdx disc = pass_emit(
          seq_of(out), ir::Opcode::EnumTagLoad, i32_ty, {end_place}, span);
      const u32 exit_index = spawn(out);
      std::vector<u32> variant_blocks(shape.variants.size(), exit_index);
      for (u32 v = 0; v < shape.variants.size(); ++v) {
        const ir::TypeIdxRange fields = variant_fields(type, v);
        bool any = false;
        for (ir::TypeIdx field : fields) {
          if (may_end(field)) {
            any = true;
            break;
          }
        }
        if (any) {
          variant_blocks[v] = spawn(out);
        }
      }
      std::vector<ir::OperandIdx> ops;
      ops.push_back(to_operand(disc, i32_ty));
      ops.push_back(builder.operand(
          ir::Operand::from_block(out.blocks[exit_index].block, void_ty)));
      for (u32 v = 0; v < shape.variants.size(); ++v) {
        ops.push_back(imm_from_u64(ir::TypeTag::I32, i32_ty, v));
        ops.push_back(builder.operand(ir::Operand::from_block(
            out.blocks[variant_blocks[v]].block, void_ty)));
      }
      pass_emit_void(seq_of(out), ir::Opcode::Switch, ops, span);
      for (u32 v = 0; v < shape.variants.size(); ++v) {
        if (variant_blocks[v] == exit_index) {
          continue;
        }
        out.current = variant_blocks[v];
        const ir::TypeIdxRange fields = variant_fields(type, v);
        for (u32 fi = 0; fi < fields.size(); ++fi) {
          const ir::TypeIdx field = fields[fi];
          if (!may_end(field)) {
            continue;
          }
          // The address carries the field's own type; the offsets are
          // the backend's. The payload's place is the shell's
          // path with the variant and the field on it, so an end consults
          // the state the journal recorded for that payload.
          std::vector<u32> payload_path = path;
          payload_path.push_back(v);
          payload_path.push_back(fi);
          // A payload an earlier path moved out is not this variant's to
          // end; one a path may have moved ends behind its own flag.
          const State payload_state = state_of(payload_path);
          if (payload_state == State::Moved) {
            continue;
          }
          const ir::RegisterIdx field_addr =
              pass_emit(seq_of(out), ir::Opcode::EnumFieldAddr, field,
                        {place, imm_from_u64(ir::TypeTag::I32, i32_ty, v),
                         index_operand(fi)},
                        span);
          if (payload_state == State::Maybe) {
            const u32 pi = place_index(local, payload_path);
            if (pi != base::INVALID_IDX && flag[pi].is_valid()) {
              emit_guard(out, flag[pi], span, [&](Output& drop_out) {
                emit_end(drop_out, local, payload_path, field,
                         to_operand(field_addr, field), state_of, span);
              });
              continue;
            }
          }
          emit_end(out, local, payload_path, field,
                   to_operand(field_addr, field), state_of, span);
        }
        pass_emit_void(seq_of(out), ir::Opcode::Br,
                       {builder.operand(ir::Operand::from_block(
                           out.blocks[exit_index].block, void_ty))},
                       span);
      }
      out.current = exit_index;
      return;
    }
    if (node.tag == ir::TypeTag::Array) {
      // Every remaining element is there to end, walked with a counter.
      const ir::ArrayType& shape = builder.array_types()[node.as_array()];
      if (shape.count == 0 || !may_end(shape.element)) {
        return;
      }
      const ir::TypeIdx usize_ty = usize_type();
      const ir::TypeTag usize_tag = tag_of(usize_ty);
      const ir::RegisterIdx counter = pass_emit(seq_of(out), ir::Opcode::Alloca,
                                                usize_ty, {size_one}, span);
      pass_emit_void(
          seq_of(out), ir::Opcode::Store,
          {imm_from_u64(usize_tag, usize_ty, 0), to_operand(counter, usize_ty)},
          span);
      const u32 header_index = spawn(out);
      const u32 body_index = spawn(out);
      const u32 exit_index = spawn(out);
      pass_emit_void(seq_of(out), ir::Opcode::Br,
                     {builder.operand(ir::Operand::from_block(
                         out.blocks[header_index].block, void_ty))},
                     span);
      out.current = header_index;
      const ir::RegisterIdx at =
          pass_emit(seq_of(out), ir::Opcode::Load, usize_ty,
                    {to_operand(counter, usize_ty)}, span);
      const ir::TypeIdx i1 = builder.primitive(ir::TypeTag::I1);
      const ir::RegisterIdx more =
          pass_emit(seq_of(out), ir::Opcode::Lt, i1,
                    {to_operand(at, usize_ty),
                     imm_from_u64(usize_tag, usize_ty, shape.count)},
                    span);
      pass_emit_void(seq_of(out), ir::Opcode::CondBr,
                     {to_operand(more, i1),
                      builder.operand(ir::Operand::from_block(
                          out.blocks[body_index].block, void_ty)),
                      builder.operand(ir::Operand::from_block(
                          out.blocks[exit_index].block, void_ty))},
                     span);
      out.current = body_index;
      const ir::RegisterIdx index =
          pass_emit(seq_of(out), ir::Opcode::Load, usize_ty,
                    {to_operand(counter, usize_ty)}, span);
      const ir::RegisterIdx element =
          pass_emit(seq_of(out), ir::Opcode::GetElementPtr, shape.element,
                    {end_place, zero_i32, to_operand(index, usize_ty)}, span);
      const auto always_owned = [](const std::vector<u32>&) {
        return State::Owned;
      };
      // Only an element an event names can differ from Owned. Keep the
      // counter loop for the rest rather than unrolling the array.
      std::vector<u32> indices;
      for (const Place& place : tables_.places) {
        if (place.local != local || place.path.size() <= path.size() ||
            !is_prefix(path, place.path)) {
          continue;
        }
        const u32 index = place.path[path.size()];
        if (std::find(indices.begin(), indices.end(), index) == indices.end()) {
          indices.push_back(index);
        }
      }
      std::sort(indices.begin(), indices.end());
      if (indices.empty()) {
        emit_end(out, local, path, shape.element,
                 to_operand(element, shape.element), always_owned, span);
      } else {
        const u32 advance_index = spawn(out);
        const u32 default_index = spawn(out);
        for (usize i = 0; i < indices.size(); ++i) {
          const u32 special_index = spawn(out);
          const u32 following_index =
              i + 1 == indices.size() ? default_index : spawn(out);
          const ir::RegisterIdx selected =
              pass_emit(seq_of(out), ir::Opcode::Eq, i1,
                        {to_operand(index, usize_ty),
                         imm_from_u64(usize_tag, usize_ty, indices[i])},
                        span);
          pass_emit_void(seq_of(out), ir::Opcode::CondBr,
                         {to_operand(selected, i1),
                          builder.operand(ir::Operand::from_block(
                              out.blocks[special_index].block, void_ty)),
                          builder.operand(ir::Operand::from_block(
                              out.blocks[following_index].block, void_ty))},
                         span);
          out.current = special_index;
          std::vector<u32> child = path;
          child.push_back(indices[i]);
          const State state = state_of(child);
          if (state != State::Moved) {
            const u32 pi = place_index(local, child);
            if (state == State::Maybe && pi != base::INVALID_IDX &&
                flag[pi].is_valid()) {
              emit_guard(out, flag[pi], span, [&](Output& drop_out) {
                emit_end(drop_out, local, child, shape.element,
                         to_operand(element, shape.element), state_of, span);
              });
            } else {
              emit_end(out, local, child, shape.element,
                       to_operand(element, shape.element), state_of, span);
            }
          }
          pass_emit_void(seq_of(out), ir::Opcode::Br,
                         {builder.operand(ir::Operand::from_block(
                             out.blocks[advance_index].block, void_ty))},
                         span);
          out.current = following_index;
        }
        out.current = default_index;
        emit_end(out, local, path, shape.element,
                 to_operand(element, shape.element), always_owned, span);
        pass_emit_void(seq_of(out), ir::Opcode::Br,
                       {builder.operand(ir::Operand::from_block(
                           out.blocks[advance_index].block, void_ty))},
                       span);
        out.current = advance_index;
      }
      const ir::RegisterIdx next = pass_emit(
          seq_of(out), ir::Opcode::IntAdd, usize_ty,
          {to_operand(index, usize_ty), imm_from_u64(usize_tag, usize_ty, 1)},
          span);
      pass_emit_void(
          seq_of(out), ir::Opcode::Store,
          {to_operand(next, usize_ty), to_operand(counter, usize_ty)}, span);
      pass_emit_void(seq_of(out), ir::Opcode::Br,
                     {builder.operand(ir::Operand::from_block(
                         out.blocks[header_index].block, void_ty))},
                     span);
      out.current = exit_index;
      return;
    }
    if (node.tag != ir::TypeTag::Struct && node.tag != ir::TypeTag::Tuple) {
      // A place no walk reaches; the caller's value is left alone. The
      // sites name a binding, the explicit end does not.
      if (local < locals.size()) {
        const u32 index = bag.emit<i18n::Key::LowerDestructorNotRun>(
            DiagCode::DropUnplaced, span, locals[local].name);
        (void)index;
      }
      return;
    }
    const ir::TypeIdxRange fields =
        node.tag == ir::TypeTag::Struct
            ? builder.struct_types()[node.as_struct()].fields
            : builder.tuple_types()[node.as_tuple()].elements;
    for (u32 i = 0; i < fields.size(); ++i) {
      const ir::TypeIdx field = fields[i];
      if (!may_end(field)) {
        continue;
      }
      std::vector<u32> child = path;
      child.push_back(i);
      const State state = state_of(child);
      if (state == State::Moved) {
        continue;
      }
      const ir::RegisterIdx gep =
          pass_emit(seq_of(out), ir::Opcode::GetElementPtr, field,
                    {place, zero_i32, index_operand(i)}, span);
      const ir::OperandIdx child_place = to_operand(gep, field);
      if (state == State::Maybe) {
        const u32 pi = place_index(local, child);
        if (pi != base::INVALID_IDX && flag[pi].is_valid()) {
          emit_guard(out, flag[pi], span, [&](Output& drop_out) {
            emit_end(drop_out, local, child, field, child_place, state_of,
                     span);
          });
          continue;
        }
      }
      emit_end(out, local, child, field, child_place, state_of, span);
    }
  };

  // Same arena shape as the point rows above. A store contributes two
  // actions, the end it places over the old value and the clear after it.
  std::vector<Action>& action_flat = tables_.action_flat;
  action_flat.clear();
  std::vector<Window>& actions = tables_.actions;
  actions.assign(block_count, Window{});
  {
    const std::span<u32> events = column(5);
    const std::span<u32> sites = column(6);
    const std::span<u32> cursor = column(7);
    for (const OwnershipEvent& event : ownership_) {
      events[at(event.block)] +=
          event.kind == OwnershipEvent::Kind::Store ? 2 : 1;
    }
    for (const EndSite& site : end_sites_) {
      ++sites[at(site.block)];
    }
    u32 head = 0;
    for (u32 b = 0; b < block_count; ++b) {
      const u32 len = events[b] + sites[b];
      actions[b] = Window{head, len};
      head += len;
    }
    action_flat.resize(head);
    // A block's sites come before its events.
    for (u32 b = 0; b < block_count; ++b) {
      cursor[b] = actions[b].head;
    }
    for (u32 si = 0; si < end_sites_.size(); ++si) {
      const EndSite& site = end_sites_[si];
      const u32 b = at(site.block);
      action_flat[cursor[b]++] =
          Action{site.offset, site.seq, Action::Kind::Site, si};
    }
    for (u32 b = 0; b < block_count; ++b) {
      cursor[b] = actions[b].head + sites[b];
    }
    for (u32 ei = 0; ei < ownership_.size(); ++ei) {
      const OwnershipEvent& event = ownership_[ei];
      const u32 b = at(event.block);
      u32& at_cursor = cursor[b];
      switch (event.kind) {
        case OwnershipEvent::Kind::Bind:
          action_flat[at_cursor++] =
              Action{event.offset, event.seq, Action::Kind::Bind, ei};
          break;
        case OwnershipEvent::Kind::Move:
          action_flat[at_cursor++] =
              Action{event.offset, event.seq, Action::Kind::Move, ei};
          break;
        case OwnershipEvent::Kind::Store:
          action_flat[at_cursor++] =
              Action{event.offset - 1, event.seq, Action::Kind::StoreEnd, ei};
          action_flat[at_cursor++] =
              Action{event.offset, event.seq, Action::Kind::StoreClear, ei};
          break;
        case OwnershipEvent::Kind::StoreElement:
          // The address names no path, so no flag names what the store
          // replaced: only the end is placed.
          action_flat[at_cursor++] =
              Action{event.offset - 1, event.seq, Action::Kind::StoreEnd, ei};
          break;
        case OwnershipEvent::Kind::DropInPlace:
        case OwnershipEvent::Kind::Discard:
          action_flat[at_cursor++] =
              Action{event.offset, event.seq, Action::Kind::DropHere, ei};
          break;
      }
    }
  }
  for (const Window window : actions) {
    std::sort(action_flat.begin() + window.head,
              action_flat.begin() + window.head + window.len,
              [](const Action& a, const Action& b) {
                if (a.offset != b.offset) {
                  return a.offset < b.offset;
                }
                if (a.seq != b.seq) {
                  return a.seq < b.seq;
                }
                return static_cast<u8>(a.kind) < static_cast<u8>(b.kind);
              });
  }

  auto create_flag = [&](u32 pi, diag::Span span) {
    const ir::RegisterIdx reg = claim_reg();
    const ir::OperandIdx alloca_head =
        ir::OperandIdx(static_cast<u32>(builder.state().operands.size()));
    builder.operand(ir::Operand(builder.state().operands[size_one.idx]));
    const ir::InstructionIdx alloca =
        builder.instr({.op = ir::Opcode::Alloca,
                       .flags = {},
                       .dst = reg,
                       .measure = ir::TypeIdx::invalid(),
                       .operands = {alloca_head, 1}});
    builder.reg({.type = i1, .def_idx = alloca});
    instr_spans_.push_back(span);
    instr_traces_.push_back(LoweredPackage::NO_SPECIALIZATION_TRACE);
    const ir::OperandIdx value = bool_operand(false);
    const ir::OperandIdx ptr = to_operand(reg, i1);
    const ir::OperandIdx store_head =
        ir::OperandIdx(static_cast<u32>(builder.state().operands.size()));
    builder.operand(ir::Operand(builder.state().operands[value.idx]));
    builder.operand(ir::Operand(builder.state().operands[ptr.idx]));
    const ir::InstructionIdx clear =
        builder.instr({.op = ir::Opcode::Store,
                       .flags = {},
                       .dst = ir::RegisterIdx(base::INVALID_IDX),
                       .measure = ir::TypeIdx::invalid(),
                       .operands = {store_head, 2}});
    instr_spans_.push_back(span);
    instr_traces_.push_back(LoweredPackage::NO_SPECIALIZATION_TRACE);
    flag[pi] = reg;
    return std::pair<ir::InstructionIdx, ir::InstructionIdx>{alloca, clear};
  };

  auto run_site = [&](u32 si, Output& out) {
    const EndSite& site = end_sites_[si];
    for (usize k = site.locals.size(); k > 0; --k) {
      const u32 local = site.locals[k - 1];
      const Local& info = locals[local];
      if (!may_end(info.type)) {
        continue;
      }
      auto state_of = [&](const std::vector<u32>& path) {
        return state_at(local, path, at(site.block), site.offset, site.seq);
      };
      const State root =
          state_at(local, {}, at(site.block), site.offset, site.seq);
      if (root == State::Moved) {
        continue;
      }
      const ir::OperandIdx place = to_operand(info.addr, info.type);
      // A later site can end the same place. Guard even an Owned end
      // when a flag exists: the guarded end latches the flag, so the
      // later site cannot end the value twice.
      if (root == State::Maybe || root == State::Owned) {
        const u32 pi = place_index(local, {});
        if (pi != base::INVALID_IDX && flag[pi].is_valid()) {
          emit_guard(out, flag[pi], site.span, [&](Output& drop_out) {
            emit_end(drop_out, local, {}, info.type, place, state_of,
                     site.span);
          });
          continue;
        }
      }
      emit_end(out, local, {}, info.type, place, state_of, site.span);
    }
  };

  // The value a store over a place no path names replaces. Only the
  // root's state says whether a value is there: an element the
  // function may have moved out is not one to end.
  const auto owned_path = [](const std::vector<u32>&) { return State::Owned; };
  auto run_store_element_end = [&](u32 ei, Output& out) {
    const OwnershipEvent& event = ownership_[ei];
    if (!may_end(event.place_type)) {
      return;
    }
    if (event.local != base::INVALID_IDX) {
      const State root = state_at(event.local, {}, at(event.block),
                                  event.offset - 1, event.seq);
      if (root == State::Moved) {
        return;
      }
      const u32 pi = place_index(event.local, {});
      if (root == State::Maybe && pi != base::INVALID_IDX &&
          flag[pi].is_valid()) {
        emit_guard(out, flag[pi], event.span, [&](Output& drop_out) {
          emit_end(drop_out, base::INVALID_IDX, {}, event.place_type,
                   event.place, owned_path, event.span);
        });
        return;
      }
    }
    emit_end(out, base::INVALID_IDX, {}, event.place_type, event.place,
             owned_path, event.span);
  };

  auto run_store_end = [&](u32 ei, Output& out) {
    const OwnershipEvent& event = ownership_[ei];
    if (event.kind == OwnershipEvent::Kind::StoreElement) {
      run_store_element_end(ei, out);
      return;
    }
    const Local& info = locals[event.local];
    const ir::TypeIdx type = type_at_path(info.type, event.path);
    if (!may_end(type)) {
      return;
    }
    auto state_of = [&](const std::vector<u32>& path) {
      return state_at(event.local, path, at(event.block), event.offset - 1,
                      event.seq);
    };
    const State state = state_of(event.path);
    if (state == State::Moved) {
      return;
    }
    ir::OperandIdx place = to_operand(info.addr, info.type);
    ir::TypeIdx walked = info.type;
    for (u32 step : event.path) {
      const ir::TypeIdx child = step_type(builder, type_origins_, walked, step);
      if (child.idx == builder.error_type().idx) {
        return;
      }
      const ir::RegisterIdx gep =
          pass_emit(seq_of(out), ir::Opcode::GetElementPtr, child,
                    {place, zero_i32, index_operand(step)}, event.span);
      place = to_operand(gep, child);
      walked = child;
    }
    if (state == State::Maybe) {
      const u32 pi = place_index(event.local, event.path);
      if (pi != base::INVALID_IDX && flag[pi].is_valid()) {
        emit_guard(out, flag[pi], event.span, [&](Output& drop_out) {
          emit_end(drop_out, event.local, event.path, type, place, state_of,
                   event.span);
        });
        return;
      }
    }
    emit_end(out, event.local, event.path, type, place, state_of, event.span);
  };

  std::vector<Output>& outputs = tables_.outputs;
  if (outputs.size() < block_count) {
    outputs.resize(block_count);
  }
  for (u32 b = 0; b < block_count; ++b) {
    Output& out = outputs[b];
    out.blocks.clear();
    out.blocks.reserve(INITIAL_OUT_BLOCKS);
    out.blocks.push_back(OutBlock{fn_blocks_[b], ir::InstrSeq{}});
    out.current = 0;
    const base::IdxRange<ir::InstructionIdx> range = streams_[b].finish();
    const u32 count = range.size();
    const Window action_window = actions[b];
    usize action_at = 0;
    for (u32 boundary = 0; boundary <= count; ++boundary) {
      while (action_at < action_window.len &&
             action_flat[action_window.head + action_at].offset == boundary) {
        const Action& action = action_flat[action_window.head + action_at];
        ++action_at;
        switch (action.kind) {
          case Action::Kind::Site: run_site(action.index, out); break;
          case Action::Kind::Bind: {
            const OwnershipEvent& event = ownership_[action.index];
            if (event.local == base::INVALID_IDX) {
              break;
            }
            for (u32 pi = place_head[event.local]; pi != base::INVALID_IDX;
                 pi = place_next[pi]) {
              if (!flag_needed[pi] || flag[pi].is_valid()) {
                continue;
              }
              const std::pair<ir::InstructionIdx, ir::InstructionIdx> pair =
                  create_flag(pi, event.span);
              seq_of(out).push(pair.first);
              seq_of(out).push(pair.second);
            }
            break;
          }
          case Action::Kind::Move: {
            const OwnershipEvent& event = ownership_[action.index];
            const u32 pi = place_index(event.local, event.path);
            if (pi != base::INVALID_IDX && flag[pi].is_valid()) {
              pass_emit_void(seq_of(out), ir::Opcode::Store,
                             {bool_operand(true), to_operand(flag[pi], i1)},
                             event.span);
            }
            break;
          }
          case Action::Kind::StoreEnd: run_store_end(action.index, out); break;
          case Action::Kind::DropHere: {
            const OwnershipEvent& event = ownership_[action.index];
            // A discard ends a place its owner still names, so the value
            // goes and the place stays: the borrow checker reads the owner
            // as whole until the construct that discarded the value takes
            // it, and marks it there.
            const u32 owner = event.kind == OwnershipEvent::Kind::Discard
                                  ? base::INVALID_IDX
                                  : event.local;
            // The end walks the fields the place still holds: a field a
            // binding moved out is skipped the way the owner's own end
            // skips it. A place no local names (a temporary) ends whole.
            std::function<State(const std::vector<u32>&)> state_of_drop =
                owned_path;
            if (event.local != base::INVALID_IDX) {
              state_of_drop = [&](const std::vector<u32>& child) {
                std::vector<u32> full = event.path;
                full.insert(full.end(), child.begin(), child.end());
                return state_at(event.local, full, at(event.block),
                                event.offset, event.seq);
              };
            }
            emit_end(out, owner, event.path, event.place_type, event.place,
                     state_of_drop, event.span);
            break;
          }
          case Action::Kind::StoreClear: {
            const OwnershipEvent& event = ownership_[action.index];
            if (event.local == base::INVALID_IDX) {
              break;
            }
            for (u32 pi = place_head[event.local]; pi != base::INVALID_IDX;
                 pi = place_next[pi]) {
              if (flag[pi].is_valid() &&
                  is_prefix(event.path, places[pi].path)) {
                pass_emit_void(seq_of(out), ir::Opcode::Store,
                               {bool_operand(false), to_operand(flag[pi], i1)},
                               event.span);
              }
            }
            break;
          }
        }
      }
      if (boundary == count) {
        break;
      }
      pass_copy(seq_of(out), range[boundary]);
    }
  }

  for (u32 b = 0; b < block_count; ++b) {
    for (OutBlock& block : outputs[b].blocks) {
      streams_[at(block.block)] = block.seq;
    }
  }
}

void Lowerer::place_ends() {
  if (failed || (ownership_.empty() && end_sites_.empty())) {
    return;
  }
  const DropElaborationInputs inputs{
      .needs_drop = pkg.needs_drop,
      .not_movable = pkg.not_movable,
      .summary_drops = summary_drops_,
      .drop_glue = pkg.drop_glue,
      .builder = builder,
      .bag = bag,
      .strings = strings,
      .locals = locals,
      .end_exempt = end_exempt_,
      .ownership = ownership_,
      .end_sites = end_sites_,
      .instr_spans = instr_spans_,
      .instr_traces = instr_traces_,
      .streams = streams_,
      .blocks = fn_blocks_,
      .base = fn_block_base_,
      .type_origins = type_origins_,
      .size_one = size_one,
      .zero_i32 = zero_i32,
      .drop_method =
          [this](u32 mod, u32 method) {
            const analyzer::CheckedModule& def = pkg.modules[mod];
            const analyzer::CheckedModule::MethodInfo& info =
                def.methods[method];
            return fn_index(mod, info.item, info.name, info.params, info.ret,
                            generic_inst_index(info.self_type), {},
                            ir::SymbolKind::Method, /*extra_generics=*/{},
                            info.self_type);
          },
      .reserve_block = [this] { return reserve_block(); },
  };
  elaborate_drops(inputs, drop_working_set_);
}

void elaborate_drops(const DropElaborationInputs& inputs,
                     DropWorkingSet& working) {
  DropElaborator pass(inputs, working.tables());
  pass.run();
}

void elaborate_drops(const DropElaborationInputs& inputs) {
  DropWorkingSet working;
  elaborate_drops(inputs, working);
}

// A type copy chain is short; the bound keeps a cycle from looping.
constexpr u32 MAX_COPY_CHAIN = 8;

ir::TypeIdx canonical_origin(std::span<const u32> type_origins,
                             ir::TypeIdx type) {
  for (u32 step = 0; step < MAX_COPY_CHAIN; ++step) {
    if (type.idx >= type_origins.size()) {
      return type;
    }
    const u32 origin = type_origins[type.idx];
    if (origin == base::INVALID_IDX || origin == type.idx) {
      return type;
    }
    type = ir::TypeIdx(origin);
  }
  return type;
}

ir::TypeIdx type_at_path(ir::StorageBuilder& builder,
                         std::span<const u32> type_origins,
                         ir::TypeIdx type,
                         std::span<const u32> path) {
  ir::TypeIdx current = canonical_origin(type_origins, type);
  for (u32 index : path) {
    current = step_type(builder, type_origins, current, index);
    if (current.idx == builder.error_type().idx) {
      return current;
    }
  }
  return current;
}

bool walks_destructor(std::span<const u8> needs_drop,
                      const ir::StorageBuilder& builder,
                      std::span<const u32> type_origins,
                      ir::TypeIdx type) {
  if (type.idx < needs_drop.size()) {
    return needs_drop[type.idx] != 0;
  }
  // A type interned after the analyzer sized the table - the lowering
  // builds tuple and reference types, a closure's environment among
  // them - answers from its structure. A storage copy follows the
  // copy back to the declaration the analyzer measured; the fields'
  // entries are in the table; a reference owns nothing; and a value
  // cycle cannot reach here because the checker rejects one before
  // lowering runs.
  const ir::TypeIdx origin = type.idx < type_origins.size() &&
                                     type_origins[type.idx] != base::INVALID_IDX
                                 ? ir::TypeIdx(type_origins[type.idx])
                                 : type;
  if (origin.idx != type.idx) {
    return walks_destructor(needs_drop, builder, type_origins, origin);
  }
  const ir::TypeNode& node = builder.types()[type];
  switch (node.tag) {
    case ir::TypeTag::Tuple: {
      const ir::TupleType& tuple = builder.tuple_types()[node.as_tuple()];
      for (ir::TypeIdx element : tuple.elements) {
        if (walks_destructor(needs_drop, builder, type_origins, element)) {
          return true;
        }
      }
      return false;
    }
    case ir::TypeTag::Array:
      return walks_destructor(needs_drop, builder, type_origins,
                              builder.array_types()[node.as_array()].element);
    case ir::TypeTag::Struct: {
      const ir::StructType& shape = builder.struct_types()[node.as_struct()];
      for (const ir::TypeIdx field : shape.fields) {
        if (walks_destructor(needs_drop, builder, type_origins, field)) {
          return true;
        }
      }
      return false;
    }
    case ir::TypeTag::Enum: {
      const ir::EnumType& shape = builder.enum_types()[node.as_enum()];
      for (ir::EnumVariantTypeIdx vidx = shape.variants.head();
           vidx.idx < shape.variants.head().idx + shape.variants.size();
           vidx = ir::EnumVariantTypeIdx(vidx.idx + 1)) {
        const ir::EnumVariantType& variant = builder.enum_variant_types()[vidx];
        for (const ir::TypeIdx field : variant.fields) {
          if (walks_destructor(needs_drop, builder, type_origins, field)) {
            return true;
          }
        }
      }
      return false;
    }
    default: return false;
  }
}

bool may_end(std::span<const u8> needs_drop,
             const ir::StorageBuilder& builder,
             std::span<const u32> type_origins,
             ir::TypeIdx type) {
  return walks_destructor(needs_drop, builder, type_origins, type) ||
         ir::type_names_param(builder.state(), type);
}

void emit_internal_error(diag::DiagBag& bag,
                         diag::Span span,
                         std::string_view what) {
  const u32 index =
      bag.emit<i18n::Key::LowerInternalError>(DiagCode::Internal, span, what);
  (void)index;
}

void emit_summary_drop_not_carried(diag::DiagBag& bag,
                                   const ir::StorageState& state,
                                   const ir::SymbolTable& strings,
                                   diag::Span span,
                                   ir::TypeIdx type) {
  const std::string name = ir::type_display(state, strings, type);
  const u32 index = bag.emit<i18n::Key::LowerSummaryDropNotCarried>(
      DiagCode::SummaryDropNotCarried, span, name);
  (void)index;
}

}  // namespace lowering
