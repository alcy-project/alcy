// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "lowering/lowering.h"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <ranges>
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
#include "base/hash.h"
#include "base/name.h"
#include "comp/comp_value.h"
#include "debug/dcheck.h"
#include "debug/dlog.h"
#include "diag/bag.h"
#include "diag/diagnostic.h"
#include "diag/render.h"
#include "diag/span.h"
#include "fmt/format.h"
#include "fpag/base/idx.h"
#include "fpag/base/limits.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/debug/profiler/profile_scope.h"
#include "fpag/debug/profiler/profiler.h"
#include "i18n/messages.h"
#include "ir/common.h"
#include "ir/function.h"
#include "ir/immutable.h"
#include "ir/instruction_flags.h"
#include "ir/opcode.h"
#include "ir/operand.h"
#include "ir/parametric.h"
#include "ir/seq_builder.h"
#include "ir/storage.h"
#include "ir/storage_builder.h"
#include "ir/summary.h"
#include "ir/symbol_table.h"
#include "ir/type.h"
#include "ir/type_util.h"
#include "ir/verifier.h"
#include "lowering/diag_code.h"
#include "lowering/drop_elaboration.h"
#include "lowering/lowerer.h"
#include "source/source.h"

namespace lowering {

// An immutable of the given type from canonical 64 bits.
ir::Immutable immutable_from_u64(ir::TypeTag tag, ir::TypeIdx type, u64 value) {
  ir::Immutable imm{.type = type, .data = {}};
  switch (tag) {
    case ir::TypeTag::I1: imm.data.i1_value = value != 0; break;
    case ir::TypeTag::I8: imm.data.i8_value = static_cast<i8>(value); break;
    case ir::TypeTag::I16: imm.data.i16_value = static_cast<i16>(value); break;
    case ir::TypeTag::I32: imm.data.i32_value = static_cast<i32>(value); break;
    case ir::TypeTag::I64: imm.data.i64_value = static_cast<i64>(value); break;
    case ir::TypeTag::U8: imm.data.u8_value = static_cast<u8>(value); break;
    case ir::TypeTag::Char: imm.data.u8_value = static_cast<u8>(value); break;
    case ir::TypeTag::Rune: imm.data.u32_value = static_cast<u32>(value); break;
    case ir::TypeTag::U16: imm.data.u16_value = static_cast<u16>(value); break;
    case ir::TypeTag::U32: imm.data.u32_value = static_cast<u32>(value); break;
    default: imm.data.u64_value = value; break;
  }
  return imm;
}

// An operand holding an integer constant of the given type.
ir::OperandIdx imm_from_u64(ir::StorageBuilder& builder,
                            ir::TypeTag tag,
                            ir::TypeIdx type,
                            u64 value) {
  const ir::Immutable imm = immutable_from_u64(tag, type, value);
  return builder.operand(
      ir::Operand::from_immutable(builder.immutable(imm), type));
}

void Lowerer::switch_to(ir::BlockIdx block) {
  cur_ = block;
}

void Lowerer::seal_blocks(std::initializer_list<ir::BlockIdx> blocks) {
  const ir::BlockIdx saved = cur_;
  for (const ir::BlockIdx block : blocks) {
    if (!block.is_valid()) {
      continue;
    }
    switch_to(block);
    emit_void(ir::Opcode::Unreachable, {});
  }
  switch_to(saved);
}

bool Lowerer::terminated(ir::BlockIdx block) {
  for (usize i = 0; i < fn_blocks_.size(); ++i) {
    if (fn_blocks_[i].idx == block.idx) {
      const ir::InstructionIdx last = stream_last_[i];
      return last.is_valid() &&
             is_block_terminator(builder.state().instrs[last].op);
    }
  }
  return false;
}

Lowerer::Lowerer(analyzer::CheckedPackage package,
                 ir::PointerWidth width,
                 std::string_view arch,
                 ast::AstArena& ast,
                 ir::SymbolTable& strings,
                 diag::DiagBag& bag,
                 usize max_functions,
                 debug::Profiler* profiler)
    : pkg(std::move(package)),
      builder(std::move(pkg.types).unwrap().take_state()),
      width(width),
      arch(arch),
      max_functions(max_functions),
      ast(ast),
      strings(strings),
      bag(bag),
      profiler(profiler),
      comp_(analyzer::CompInputs{pkg.tree, strings, pkg.modules,
                                 pkg.generic_insts, pkg.type_origins,
                                 pkg.fn_insts},
            ast,
            builder,
            width) {
  mark_drops();
  index_origins();
  index_structs();
  index_fn_insts();
  for (const analyzer::ParametricBody& body : pkg.parametric_bodies) {
    parametric_body_items_.insert(body.item.idx);
  }
  // A method reached through a generic impl carries no item the checked
  // method table names, so the spec table is what points at its body:
  // an impl's methods hang on the impl item.
  for (const auto& impl : pkg.spec_impls) {
    if (!impl.item.is_valid() ||
        ast.items[impl.item].kind != ast::ItemKind::Impl) {
      continue;
    }
    const ast::ItemImpl& shape =
        ast.items[impl.item].payload.get<ast::ItemImpl>();
    for (ast::ItemIdx method : shape.methods) {
      spec_body_items_[impl.spec].push_back(method.idx);
    }
  }
  reserve_fn_tables();
}

void Lowerer::index_fn_insts() {
  fn_args_by_item_.reserve(pkg.fn_insts.size());
  first_fn_args_by_item_.reserve(pkg.fn_insts.size());
  fn_args_by_slot_.reserve(pkg.fn_insts.size());
  for (u32 i = 0; i < static_cast<u32>(pkg.fn_insts.size()); ++i) {
    const analyzer::FnInstance& instance = pkg.fn_insts[i];
    // The first instance of a key wins, which is what the walks this
    // replaces returned.
    fn_args_by_item_.emplace(
        (static_cast<u64>(instance.item.idx) << 32) | instance.inst, i);
    first_fn_args_by_item_.emplace(instance.item.idx, i);
    fn_args_by_slot_.emplace(
        (static_cast<u64>(instance.module) << 32) | instance.sig_index, i);
  }
}

void Lowerer::mark_drops() {
  drop_items_.assign(ast.items.size(), false);
  for (const analyzer::CheckedModule& checked : pkg.modules) {
    for (const analyzer::CheckedModule::MethodInfo& method : checked.methods) {
      if (method.is_drop && method.item.idx < drop_items_.size()) {
        drop_items_[method.item.idx] = true;
      }
    }
  }
}

void Lowerer::complete_traits() {
  const u32 count = static_cast<u32>(builder.state().types.size());
  std::vector<u8> needs(count, 0);
  std::vector<u8> anchors(count, 0);
  // The shapes whose declaration gives every instance a destructor: a
  // copy or an interned instance keeps the declaration's name, so the
  // seed reaches what the analyzer measured under another index.
  std::unordered_set<u32> drop_shapes;
  const auto seed_shape = [&](ir::TypeIdx type) {
    const ir::TypeIdx at = canonical_type(type);
    if (at.idx >= count) {
      return;
    }
    const ir::TypeNode& node = builder.state().types[at];
    if (node.tag == ir::TypeTag::Struct) {
      drop_shapes.insert(
          builder.state().struct_types[node.as_struct()].name.offset);
    } else if (node.tag == ir::TypeTag::Enum) {
      drop_shapes.insert(
          builder.state().enum_types[node.as_enum()].name.offset);
    }
  };
  for (const auto& [type, info] : structs_) {
    if (info->item.is_valid() && is_destructor(info->item)) {
      seed_shape(ir::TypeIdx(type));
    }
  }
  for (const auto& [type, info] : enums_) {
    if (info->item.is_valid() && is_destructor(info->item)) {
      seed_shape(ir::TypeIdx(type));
    }
  }
  for (u32 i = 0; i < count; ++i) {
    const ir::TypeIdx type(i);
    const ir::TypeIdx source = canonical_type(type);
    if (source.idx < pkg.needs_drop.size() && pkg.needs_drop[source.idx]) {
      needs[i] = 1;
    }
    if (source.idx < pkg.not_movable.size() && pkg.not_movable[source.idx]) {
      anchors[i] = 1;
    }
    const ir::TypeNode& node = builder.state().types[type];
    str::StringPoolId name = str::INVALID_STRING_POOL_ID;
    if (node.tag == ir::TypeTag::Struct) {
      name = builder.state().struct_types[node.as_struct()].name;
    } else if (node.tag == ir::TypeTag::Enum) {
      name = builder.state().enum_types[node.as_enum()].name;
    }
    if (name != str::INVALID_STRING_POOL_ID &&
        drop_shapes.contains(name.offset)) {
      needs[i] = 1;
    }
  }
  // The seeds close over what a value holds: an end runs its fields'
  // destructors, and a value holding an anchor is not movable. A
  // reference owns nothing, and a `MaybeUninit` ends nothing of its
  // payload, so neither passes its parts through.
  bool changed = true;
  while (changed) {
    changed = false;
    for (u32 i = 0; i < count; ++i) {
      if (needs[i] != 0 && anchors[i] != 0) {
        continue;
      }
      const ir::TypeNode& node = builder.state().types[ir::TypeIdx(i)];
      const auto absorb = [&](ir::TypeIdx child, bool holds) {
        if (child.idx >= count) {
          return;
        }
        if (holds && needs[child.idx] && needs[i] == 0) {
          needs[i] = 1;
          changed = true;
        }
        if (anchors[child.idx] && anchors[i] == 0) {
          anchors[i] = 1;
          changed = true;
        }
      };
      switch (node.tag) {
        case ir::TypeTag::Struct: {
          const ir::StructType& shape =
              builder.state().struct_types[node.as_struct()];
          if (strings.get(shape.name) == analyzer::MAYBE_UNINIT_NAME) {
            for (const ir::TypeIdx field : shape.fields) {
              absorb(field, false);
            }
            break;
          }
          for (const ir::TypeIdx field : shape.fields) {
            absorb(field, true);
          }
          break;
        }
        case ir::TypeTag::Enum: {
          const ir::EnumType& shape =
              builder.state().enum_types[node.as_enum()];
          for (ir::EnumVariantTypeIdx vidx = shape.variants.head();
               vidx.idx < shape.variants.head().idx + shape.variants.size();
               vidx = ir::EnumVariantTypeIdx(vidx.idx + 1)) {
            for (const ir::TypeIdx field :
                 builder.state().enum_variant_types[vidx].fields) {
              absorb(field, true);
            }
          }
          break;
        }
        case ir::TypeTag::Array:
          absorb(builder.state().array_types[node.as_array()].element, true);
          break;
        case ir::TypeTag::Tuple:
          for (const ir::TypeIdx element :
               builder.state().tuple_types[node.as_tuple()].elements) {
            absorb(element, true);
          }
          break;
        case ir::TypeTag::Slice:
          // Ending a slice ends nothing; a value of one cannot hold an
          // anchor, so the anchor question does not travel either.
          break;
        default: break;
      }
    }
  }
  pkg.needs_drop = std::move(needs);
  pkg.not_movable = std::move(anchors);
}

void Lowerer::ensure_traits_parallel() {
  const u32 count = static_cast<u32>(builder.state().types.size());
  while (pkg.needs_drop.size() < count) {
    const ir::TypeIdx at(static_cast<u32>(pkg.needs_drop.size()));
    pkg.needs_drop.push_back(runs_destructor(at) ? 1 : 0);
  }
  const auto origin = [this](ir::TypeIdx idx) { return canonical_type(idx); };
  while (pkg.not_movable.size() < count) {
    const ir::TypeIdx at(static_cast<u32>(pkg.not_movable.size()));
    // A const argument is never a value, so the movability question
    // does not apply to it and the structural walk refuses it.
    const bool movable =
        builder.state().types[at].tag == ir::TypeTag::Const ||
        ir::is_movable_type(builder.state(), at, pkg.not_movable, origin);
    pkg.not_movable.push_back(movable ? 0 : 1);
  }
  if (summary_drops_.size() < count) {
    summary_drops_.resize(count, 0);
  }
}

// The tables below answer a question the lowerer asks of nearly every
// instruction. Each was a walk over the whole checked package, so the cost of
// one function grew with the size of the package it belonged to.
void Lowerer::index_origins() {
  // Walking from the back meant the last entry for a copy won.
  u32 bound = 0;
  for (const auto& [copy, origin] : pkg.type_origins) {
    bound = std::max(bound, copy.idx);
  }
  type_origins_.assign(bound + 1, base::INVALID_IDX);
  // Forward in entry order, so the last entry for a copy wins, the way
  // the map's back walk with an insert-if-absent decided it.
  for (const auto& [copy, origin] : pkg.type_origins) {
    type_origins_[copy.idx] = origin.idx;
  }
}

void Lowerer::index_structs() {
  for (const analyzer::CheckedModule& checked : pkg.modules) {
    for (const analyzer::CheckedModule::StructInfo& info : checked.structs) {
      structs_.emplace(info.type.idx, &info);
    }
    for (const analyzer::CheckedModule::EnumInfo& info : checked.enums) {
      enums_.emplace(info.type.idx, &info);
    }
    for (const analyzer::CheckedModule::VariantUse& use : checked.variants) {
      // A use site names the path it wrote and the instantiation it was read
      // under, so those two are what the table is keyed by.
      variants_.emplace(
          (static_cast<u64>(use.path.idx) << 32) | static_cast<u64>(use.inst),
          &use);
    }
  }
  for (u32 i = 0; i < static_cast<u32>(pkg.generic_insts.size()); ++i) {
    generic_insts_.emplace(pkg.generic_insts[i].idx, i);
  }
}

ir::RegisterIdx Lowerer::claim_reg() {
  return ir::RegisterIdx(static_cast<u32>(builder.state().registers.size()));
}

// An instruction names its operands as a consecutive range of the table. A
// lone operand is a range by itself, and lowering builds the operands of an
// instruction right before emitting it, so a wider range reuses the tail it
// sits at; the operands of an input built earlier are re-appended instead,
// which leaves them fresh and contiguous.
ir::RegisterIdx Lowerer::emit(ir::Opcode op,
                              ir::TypeIdx type,
                              std::span<const ir::OperandIdx> ops,
                              ir::InstructionFlags flags) {
  const ir::RegisterIdx dst = claim_reg();
  const ir::OperandIdxRange range = operand_range(ops);
  const ir::InstructionIdx instr =
      builder.instr({.op = op,
                     .flags = flags,
                     .dst = dst,
                     .measure = ir::TypeIdx::invalid(),
                     .operands = range});
  builder.reg({.type = type, .def_idx = instr});
  const usize slot = at(cur_);
  streams_[slot].push(instr);
  stream_last_[slot] = instr;
  instr_spans_.push_back(cur_span_);
  instr_traces_.push_back(LoweredPackage::NO_SPECIALIZATION_TRACE);
  return dst;
}

ir::RegisterIdx Lowerer::emit(ir::Opcode op,
                              ir::TypeIdx type,
                              std::initializer_list<ir::OperandIdx> ops,
                              ir::InstructionFlags flags) {
  return emit(op, type,
              std::span<const ir::OperandIdx>(ops.begin(), ops.size()), flags);
}

ir::RegisterIdx Lowerer::emit_type_query(ir::Opcode op, ir::TypeIdx measure) {
  if (failed) {
    return ir::RegisterIdx(base::INVALID_IDX);
  }
  const ir::TypeIdx usize_ty = usize_type();
  const ir::RegisterIdx dst = claim_reg();
  const ir::OperandIdx head =
      ir::OperandIdx(static_cast<u32>(builder.state().operands.size()));
  const ir::InstructionIdx instr = builder.instr({.op = op,
                                                  .flags = {},
                                                  .dst = dst,
                                                  .measure = measure,
                                                  .operands = {head, 0}});
  builder.reg({.type = usize_ty, .def_idx = instr});
  streams_[at(cur_)].push(instr);
  stream_last_[at(cur_)] = instr;
  instr_spans_.push_back(cur_span_);
  instr_traces_.push_back(LoweredPackage::NO_SPECIALIZATION_TRACE);
  return dst;
}

const std::vector<ir::TypeIdx>& Lowerer::fn_instance_args(u32 module,
                                                          u32 sig_index) const {
  static const std::vector<ir::TypeIdx> none;
  const auto found =
      fn_args_by_slot_.find((static_cast<u64>(module) << 32) | sig_index);
  if (found == fn_args_by_slot_.end()) {
    return none;
  }
  return pkg.fn_insts[found->second].args;
}

ir::TypeIdx Lowerer::func_signature(const std::vector<ir::TypeIdx>& params,
                                    ir::TypeIdx ret) {
  ir::TypeSeq seq;
  for (const ir::TypeIdx param : params) {
    seq.push(storage_copy(param));
  }
  return builder.func_type(seq.finish(), ret);
}

ir::ParametricCalleeIdx Lowerer::parametric_callee_record(
    ir::ParametricCalleeKind kind,
    ir::FunctionIdx function,
    str::StringPoolId spec,
    str::StringPoolId method,
    const std::vector<ir::TypeIdx>& args) {
  ir::TypeSeq seq;
  for (const ir::TypeIdx arg : args) {
    seq.push(storage_copy(arg));
  }
  return builder.parametric_callee(ir::ParametricCallee{
      .kind = kind,
      .function = kind == ir::ParametricCalleeKind::Generic
                      ? function
                      : ir::FunctionIdx::invalid(),
      .spec = spec,
      .method = method,
      .args = seq.finish(),
  });
}

ir::ParametricCalleeIdx Lowerer::generic_callee(
    ast::ItemIdx item,
    const std::vector<ir::TypeIdx>& args,
    diag::Span span) {
  const auto found = parametric_fn_by_item_.find(item.idx);
  if (found == parametric_fn_by_item_.end()) {
    internal(span, "a generic callee has no parametric body");
    return ir::ParametricCalleeIdx(base::INVALID_IDX);
  }
  return parametric_callee_record(ir::ParametricCalleeKind::Generic,
                                  found->second, str::INVALID_STRING_POOL_ID,
                                  str::INVALID_STRING_POOL_ID, args);
}

Val Lowerer::emit_parametric_call(const std::vector<ir::OperandIdx>& ops,
                                  const std::vector<ir::TypeIdx>& params,
                                  ir::TypeIdx ret,
                                  ir::ParametricCalleeIdx callee,
                                  diag::Span span) {
  (void)span;
  const ir::TypeIdx sig_type = func_signature(params, ret);
  std::vector<ir::OperandIdx> operands;
  operands.reserve(ops.size() + 1);
  operands.push_back(
      builder.operand(ir::Operand::from_parametric_callee(callee, sig_type)));
  operands.insert(operands.end(), ops.begin(), ops.end());
  const ir::TypeTag ret_tag = tag_of(ret);
  if (ret_tag == ir::TypeTag::Never) {
    emit_void(ir::Opcode::Call, operands);
    emit_void(ir::Opcode::Unreachable, {});
    return Val{size_one, ret, false, false};
  }
  if (ret_tag == ir::TypeTag::Void) {
    emit_void(ir::Opcode::Call, operands);
    return Val{size_one, ret, false, false};
  }
  const ir::RegisterIdx dst = emit(ir::Opcode::Call, ret, operands);
  return Val{to_operand(dst, ret), ret, false, false};
}

void Lowerer::emit_void(ir::Opcode op,
                        std::span<const ir::OperandIdx> ops,
                        ir::InstructionFlags flags,
                        ir::TypeIdx measure) {
  // A store to a zero-sized place writes nothing. The value a `()`
  // expression carries is a placeholder with a width of its own, and
  // spilling it would land on whatever the layout put at the same
  // offset, which for a struct field is the field beside it.
  if (op == ir::Opcode::Store && ops.size() == 2 &&
      is_zst(builder.state().operands[ops[1]].type)) {
    return;
  }
  const ir::OperandIdxRange range = operand_range(ops);
  const ir::InstructionIdx void_instr =
      builder.instr({.op = op,
                     .flags = flags,
                     .dst = ir::RegisterIdx(base::INVALID_IDX),
                     .measure = measure,
                     .operands = range});
  const usize slot = at(cur_);
  streams_[slot].push(void_instr);
  stream_last_[slot] = void_instr;
  instr_spans_.push_back(cur_span_);
  instr_traces_.push_back(LoweredPackage::NO_SPECIALIZATION_TRACE);
}

void Lowerer::emit_void(ir::Opcode op,
                        std::initializer_list<ir::OperandIdx> ops,
                        ir::InstructionFlags flags,
                        ir::TypeIdx measure) {
  emit_void(op, std::span<const ir::OperandIdx>(ops.begin(), ops.size()), flags,
            measure);
}

Val Lowerer::materialize_slow(Val v) {
  // A borrowed place holds what its reference's owner still ends:
  // reading a non-`Copy` value out of it would leave that value owned
  // twice. A raw pointer names no owner, so its place reads as a move,
  // and a reference is a pointer: moving it transfers no value. A
  // parametric body cannot decide Copy-ness yet; the specialization
  // substitutes the argument and borrows the clone, which is where the
  // read is admitted or refused.
  if (v.borrowed && !is_copy(v.type) && !ir::is_pointer_type(tag_of(v.type)) &&
      cur_inst_ != analyzer::PARAM_INST) {
    const u32 index = bag.emit<i18n::Key::LowerMoveOutOfBorrow>(
        DiagCode::ValueOutOfBorrow, cur_span_);
    (void)index;
  }
  const ir::RegisterIdx reg = emit(ir::Opcode::Load, v.type, {v.op});
  return Val{to_operand(reg, v.type), v.type, false, false};
}

bool Lowerer::is_zst(ir::TypeIdx type) const {
  // A structural question, so an unspecialized parameter inside an
  // aggregate does not ask layout for a type that has none yet.
  const ir::StorageState& state = builder.state();
  const ir::TypeNode& node = state.types[type];
  switch (node.tag) {
    case ir::TypeTag::Void:
    case ir::TypeTag::Never:
    case ir::TypeTag::Error: return true;
    case ir::TypeTag::Array: {
      const ir::ArrayType& shape = state.array_types[node.as_array()];
      return shape.count == 0 || is_zst(shape.element);
    }
    case ir::TypeTag::Tuple: {
      for (ir::TypeIdx element : state.tuple_types[node.as_tuple()].elements) {
        if (!is_zst(element)) {
          return false;
        }
      }
      return true;
    }
    case ir::TypeTag::Struct: {
      for (ir::TypeIdx field : state.struct_types[node.as_struct()].fields) {
        if (!is_zst(field)) {
          return false;
        }
      }
      return true;
    }
    case ir::TypeTag::Enum: return ir::enum_is_zst(state, type);
    default: return false;
  }
}

Val Lowerer::address_of(Val v) {
  if (v.address) {
    return v;
  }
  if (is_zst(v.type)) {
    // No storage exists to point at. An aligned but dangling address is
    // enough for every operation that can name a zero-sized place:
    // borrowing it, indexing an array of them, or passing it as a
    // placeholder. Nothing loads or stores through the pointer.
    const u64 align = ir::type_layout(builder.state(), v.type, width).align;
    const ir::RegisterIdx dangling =
        emit(ir::Opcode::TypeCast, builder.primitive(ir::TypeTag::Ptr),
             {const_usize(align)});
    return Val{to_operand(dangling, v.type), v.type, true, v.place};
  }
  const Val material = materialize(v);
  const ir::RegisterIdx addr = emit(ir::Opcode::Alloca, v.type, {size_one});
  emit_void(ir::Opcode::Store, {material.op, to_operand(addr, v.type)});
  return Val{to_operand(addr, v.type), v.type, true, v.place};
}

bool Lowerer::place_of_register(u32 reg,
                                u32& local_out,
                                std::vector<u32>& path) const {
  if (locals.size() <= LOCAL_KEY_LIMIT) {
    for (u32 i = 0; i < static_cast<u32>(locals.size()); ++i) {
      if (locals[i].addr.idx == reg) {
        local_out = i;
        return true;
      }
    }
  } else {
    const LocalIndex& index = local_index();
    const auto found = index.by_reg.find(reg);
    if (found != index.by_reg.end()) {
      local_out = found->second;
      return true;
    }
  }
  const ir::StorageState& state = builder.state();
  if (reg >= static_cast<u32>(state.registers.size()) ||
      !state.registers[ir::RegisterIdx(reg)].def_idx.is_valid()) {
    return false;
  }
  const ir::Instruction& instr =
      state.instrs[state.registers[ir::RegisterIdx(reg)].def_idx];
  // An enum payload is a constant variant and field from the place it
  // sits in; the path names both so a payload binding's move event can
  // point at it.
  if (instr.op == ir::Opcode::EnumFieldAddr && instr.operands.size() == 3) {
    const ir::Operand& base = state.operands[instr.operands.head()];
    const ir::Operand& variant =
        state.operands[ir::OperandIdx(instr.operands.head().idx + 1)];
    const ir::Operand& field =
        state.operands[ir::OperandIdx(instr.operands.head().idx + 2)];
    if (!base.is<ir::RegisterIdx>() || !variant.is<ir::ImmutableIdx>() ||
        !field.is<ir::ImmutableIdx>()) {
      return false;
    }
    const ir::Immutable& v_slot = state.immutables[variant.as_immutable()];
    const ir::Immutable& f_slot = state.immutables[field.as_immutable()];
    if (tag_of(v_slot.type) != ir::TypeTag::I32 ||
        tag_of(f_slot.type) != ir::TypeTag::I32) {
      return false;
    }
    if (!place_of_register(base.as_register().idx, local_out, path)) {
      return false;
    }
    path.push_back(static_cast<u32>(v_slot.data.i32_value));
    path.push_back(static_cast<u32>(f_slot.data.i32_value));
    return true;
  }
  // A relabel of an address is the same place: a reference cast of an
  // enum payload keeps the payload's path, so a move event recorded
  // through the reference still names what it moved.
  if (instr.op == ir::Opcode::TypeCast && instr.operands.size() == 1) {
    const ir::TypeTag result =
        tag_of(state.registers[ir::RegisterIdx(reg)].type);
    if (!is_ref_tag(result) && !ir::is_raw_ptr_type(result)) {
      return false;
    }
    const ir::Operand& inner = state.operands[instr.operands.head()];
    if (!inner.is<ir::RegisterIdx>()) {
      return false;
    }
    return place_of_register(inner.as_register().idx, local_out, path);
  }
  // A field or tuple slot is a constant-index GEP from the place it sits
  // in; anything else (a dynamic index, a load) names no tracked path.
  if (instr.op != ir::Opcode::GetElementPtr || instr.operands.size() != 3) {
    return false;
  }
  const ir::Operand& base = state.operands[instr.operands.head()];
  const ir::Operand& index =
      state.operands[ir::OperandIdx(instr.operands.head().idx + 2)];
  if (!base.is<ir::RegisterIdx>() || !index.is<ir::ImmutableIdx>()) {
    return false;
  }
  const ir::Immutable& slot = state.immutables[index.as_immutable()];
  u32 field = 0;
  switch (tag_of(slot.type)) {
    case ir::TypeTag::I8: field = static_cast<u32>(slot.data.i8_value); break;
    case ir::TypeTag::I16: field = static_cast<u32>(slot.data.i16_value); break;
    case ir::TypeTag::I32: field = static_cast<u32>(slot.data.i32_value); break;
    case ir::TypeTag::I64: field = static_cast<u32>(slot.data.i64_value); break;
    case ir::TypeTag::U8: field = static_cast<u32>(slot.data.u8_value); break;
    case ir::TypeTag::U16: field = static_cast<u32>(slot.data.u16_value); break;
    case ir::TypeTag::U32: field = slot.data.u32_value; break;
    case ir::TypeTag::U64: field = static_cast<u32>(slot.data.u64_value); break;
    default: return false;
  }
  if (!place_of_register(base.as_register().idx, local_out, path)) {
    return false;
  }
  path.push_back(field);
  return true;
}

std::optional<std::string_view> Lowerer::custom_drop_name(
    ir::TypeIdx type) const {
  const ir::TypeIdx origin = canonical_type(type);
  if (origin.idx >= pkg.drop_glue.size() ||
      pkg.drop_glue[origin.idx].index == base::INVALID_IDX) {
    return std::nullopt;
  }
  // Every glue entry names a destructor an `impl` block declared, so the
  // type it belongs to is a struct or an enum and holds its own name.
  const ir::TypeNode node = builder.types()[origin];
  if (node.tag == ir::TypeTag::Struct) {
    return strings.get(builder.struct_types()[node.as_struct()].name);
  }
  if (node.tag == ir::TypeTag::Enum) {
    return strings.get(builder.enum_types()[node.as_enum()].name);
  }
  DCHECK(false);
  return std::nullopt;
}

bool Lowerer::destructure_refused(ir::TypeIdx type,
                                  ir::OperandIdx op,
                                  diag::Span span) {
  const std::optional<std::string_view> holder = custom_drop_name(type);
  if (!holder.has_value()) {
    return false;
  }
  // The destructor body is the one scope that may take its own receiver
  // apart: its fields end where the body moves them.
  u32 local = 0;
  std::vector<u32> path;
  const ir::Operand& operand = builder.state().operands[op.idx];
  if (operand.is<ir::RegisterIdx>() &&
      place_of_register(operand.as_register().idx, local, path) &&
      local == end_exempt_) {
    return false;
  }
  const u32 index = bag.emit<i18n::Key::LowerMoveOutOfDestructor>(
      DiagCode::MoveOutOfDestructor, span, *holder);
  (void)index;
  failed = true;
  return true;
}

ir::TypeIdx Lowerer::type_at_path(ir::TypeIdx type, std::span<const u32> path) {
  return lowering::type_at_path(builder, type_origins_, type, path);
}

void Lowerer::emit_move_marker_slow(Val v, bool subsumes_parts) {
  // A closure that owns nothing is not moved: its captures are borrows,
  // so the value holds handles to storage that stays where it is and a
  // second binding shares the one loan. A shared-borrow
  // closure is `Copy` and returned above; an exclusive capture is the
  // shape `exe-closure-capture-mut` expects to hand on, so the two
  // handles share the loan there too, and whether both may write
  // through it is the borrow checker's question, not this walk's.
  if (closure_entry(v.type) != nullptr && !runs_destructor(v.type)) {
    return;
  }
  // A value whose type parameter has not settled `Copy`-ness moves
  // conservatively: the borrow pass re-decides for the substitution's
  // type.
  ir::InstructionFlags flags;
  flags.maybe_copy = ir::type_names_param(builder.state(), v.type);
  flags.subsumes_parts = subsumes_parts;
  const ir::RegisterIdx marker = emit(ir::Opcode::Move, v.type, {v.op}, flags);
  (void)marker;
}

void Lowerer::record_move_event(Val v, diag::Span span) {
  if (!v.place || !v.address || is_copy(v.type)) {
    return;
  }
  record_move_event_slow(v, span);
}

void Lowerer::record_move_event_slow(Val v, diag::Span span) {
  if (closure_entry(v.type) != nullptr && !runs_destructor(v.type)) {
    return;
  }
  const ir::Operand& operand = builder.state().operands[v.op.idx];
  if (!operand.is<ir::RegisterIdx>()) {
    return;
  }
  u32 local_index = 0;
  std::vector<u32> path;
  if (!place_of_register(operand.as_register().idx, local_index, path)) {
    return;
  }
  // A field cannot move out of a value with a user-written `drop`, because
  // the method would run on a value with a hole where the field was. The
  // receiver of the destructor being lowered is exempt at its own place:
  // the body is that method, so a field it moves into a binding ends with
  // the binding. A value reached through one of its fields still
  // keeps the check, because the field's own destructor ends the hole.
  const usize first_prefix = local_index == end_exempt_ ? 1 : 0;
  for (usize i = first_prefix; i < path.size(); ++i) {
    const ir::TypeIdx prefix = type_at_path(
        locals[local_index].type, std::span<const u32>(path.data(), i));
    const std::optional<std::string_view> holder = custom_drop_name(prefix);
    if (holder.has_value()) {
      const u32 index = bag.emit<i18n::Key::LowerMoveOutOfDestructor>(
          DiagCode::MoveOutOfDestructor, span, *holder);
      (void)index;
      return;
    }
  }
  record_event(OwnershipEvent::Kind::Move, local_index, std::move(path), span);
}

bool Lowerer::is_destructor(ast::ItemIdx item) const {
  return item.idx < drop_items_.size() && drop_items_[item.idx];
}

bool Lowerer::may_end(ir::TypeIdx type) const {
  return lowering::may_end(pkg.needs_drop, builder, type_origins_, type);
}

std::optional<u32> Lowerer::summary_module_of(ast::ItemIdx item) const {
  if (!item.is_valid()) {
    return std::nullopt;
  }
  if (!summary_module_indexed_) {
    summary_module_indexed_ = true;
    for (u32 m = 0; m < static_cast<u32>(pkg.tree.modules.size()); ++m) {
      const analyzer::ModuleNode& module = *pkg.tree.modules[m];
      if (!module.is_summary) {
        continue;
      }
      for (const ast::ItemIdx candidate : module.items) {
        summary_module_index_.emplace(candidate.idx, m);
        // A method is declared inside the impl the surface spelled, not
        // in the module's own item list.
        if (ast.items[candidate].kind != ast::ItemKind::Impl) {
          continue;
        }
        for (const ast::ItemIdx method :
             ast.items[candidate].payload.get<ast::ItemImpl>().methods) {
          summary_module_index_.emplace(method.idx, m);
        }
      }
    }
  }
  const auto found = summary_module_index_.find(item.idx);
  return found != summary_module_index_.end()
             ? std::optional<u32>(found->second)
             : std::nullopt;
}

void Lowerer::merge_summary_module(u32 module) {
  if (failed || merged_modules_.contains(module)) {
    return;
  }
  if (module >= pkg.tree.modules.size() ||
      pkg.tree.modules[module]->summary_storage == nullptr ||
      pkg.tree.modules[module]->summary_strings == nullptr) {
    internal(diag::Span{}, "a summary body has no storage to merge");
    return;
  }
  const analyzer::ModuleNode& node = *pkg.tree.modules[module];
  const ir::Storage* const storage = node.summary_storage;
  // Every module one artifact answers for shares its storage: the merge
  // copies each reached entry once, so a later module aliases the result
  // instead of appending a second copy.
  const auto merged = merged_storages_.find(storage);
  if (merged != merged_storages_.end()) {
    merged_modules_.emplace(module, merged->second);
    return;
  }
  // The functions the surface names by symbol and the bodies it carries
  // - the roots the merge follows - gathered over every module the
  // artifact answers for: a reference from one module's body reaches the
  // declarations of the rest, and a function one module writes code for
  // names its symbol wherever it is referenced.
  std::unordered_map<u32, str::StringPoolId> surface;
  std::vector<ir::FunctionIdx> carried;
  for (const analyzer::ModuleNode* const sibling : pkg.tree.modules) {
    if (sibling->summary_storage != storage) {
      continue;
    }
    for (const analyzer::SummarySymbol& symbol : sibling->summary_symbols) {
      if (!symbol.function.is_valid()) {
        continue;
      }
      if (symbol.symbol == str::INVALID_STRING_POOL_ID) {
        carried.push_back(symbol.function);
        continue;
      }
      surface.emplace(symbol.function.idx, symbol.symbol);
    }
  }
  const ir::SymbolTable& source_strings = *node.summary_strings;
  const u32 functions_before = static_cast<u32>(fns.size());
  const u32 externals_before =
      static_cast<u32>(builder.state().external_functions.size());
  const ir::StorageBases bases = builder.append_reachable(
      *storage,
      [&](str::StringPoolId id) {
        const std::optional<str::StringPoolId> copied =
            strings.intern_name_copied(source_strings.get(id));
        return copied.value_or(str::INVALID_STRING_POOL_ID);
      },
      [&](ir::FunctionIdx function) -> std::optional<str::StringPoolId> {
        const auto found = surface.find(function.idx);
        if (found == surface.end()) {
          return std::nullopt;
        }
        return found->second;
      },
      carried);
  // The declarations the merge made are this build's too: a later call
  // to the same symbol reuses the entry `declare_external` names.
  for (u32 i = externals_before;
       i < static_cast<u32>(builder.state().external_functions.size()); ++i) {
    exts.push_back({std::string(strings.get(
                        builder.state().external_functions[i].meta.name)),
                    ir::ExternalFunctionIdx(i)});
  }
  // The merged bodies take function indexes like any other. Their
  // entries carry no source, so nothing lowers them, and `fns` stays
  // in step with the table every reservation reads. The work list is
  // what lowering walks, and none of these entries is on it.
  const u32 appended =
      static_cast<u32>(builder.state().functions.size()) - functions_before;
  fns.reserve(fns.size() + appended);
  for (u32 i = 0; i < appended; ++i) {
    FnEntry merged_entry;
    merged_entry.idx = ir::FunctionIdx(functions_before + i);
    fns.push_back(std::move(merged_entry));
  }
  // The bodies arrive without spans: a diagnostic names the call the
  // dependent wrote, and the library's files are not here. The table
  // is resized so the empty entries sit at the merged instructions and
  // every later emit appends past them.
  instr_spans_.resize(builder.state().instrs.size(), diag::Span{});
  instr_traces_.resize(builder.state().instrs.size(),
                       LoweredPackage::NO_SPECIALIZATION_TRACE);
  // The trait tables run parallel to the type table. The analyzer's
  // tables may end before it - an index past the end answers from
  // structure - so the gap takes the same structural answer before the
  // carried bits are placed, and a merge that arrives after the
  // lowering interned shapes is refused rather than misaligned: a
  // carried type keeps the destructor and anchor answers its library
  // measured, and a destructor whose body did not cross stays visible
  // as a marker.
  const auto extend_traits = [&](std::vector<u8>& table,
                                 std::span<const u8> source,
                                 const std::function<u8(ir::TypeIdx)>& gap) {
    if (table.size() > bases.types) {
      return false;
    }
    while (table.size() < bases.types) {
      table.push_back(gap(ir::TypeIdx(static_cast<u32>(table.size()))));
    }
    for (usize i = 0; i < bases.type_map.size(); ++i) {
      const u32 at = bases.type_map[i];
      if (at == U32_MAX) {
        continue;
      }
      DCHECK_EQ(bases.types + at, table.size());
      table.push_back(i < source.size() ? source[i] : u8{0});
    }
    return true;
  };
  const auto drop_answer = [&](ir::TypeIdx type) -> u8 {
    return walks_destructor(pkg.needs_drop, builder, type_origins_, type) ? 1
                                                                          : 0;
  };
  const auto anchor_answer = [&](ir::TypeIdx type) -> u8 {
    const auto origin = [this](ir::TypeIdx idx) { return canonical_type(idx); };
    // A const argument is never a value; the movability question does not
    // apply to it. The non-summary path makes the same exemption before
    // it asks the same question.
    return builder.state().types[type].tag == ir::TypeTag::Const ||
                   ir::is_movable_type(builder.state(), type, pkg.not_movable,
                                       origin)
               ? 0
               : 1;
  };
  const auto no_marker = [](ir::TypeIdx) -> u8 { return 0; };
  if (!extend_traits(pkg.needs_drop, node.summary_needs_drop, drop_answer) ||
      !extend_traits(pkg.not_movable, node.summary_not_movable,
                     anchor_answer) ||
      !extend_traits(summary_drops_, node.summary_needs_drop, no_marker)) {
    internal(diag::Span{},
             "a summary merge ran after the lowering interned shapes");
    return;
  }
  merged_storages_.emplace(storage, bases);
  merged_modules_.emplace(module, bases);
}

ir::FunctionIdx Lowerer::merge_summary_function(u32 module,
                                                ir::FunctionIdx function) {
  if (!function.is_valid() || failed) {
    return ir::FunctionIdx::invalid();
  }
  merge_summary_module(module);
  if (failed || !merged_modules_.contains(module)) {
    return ir::FunctionIdx::invalid();
  }
  const std::vector<u32>& map = merged_modules_[module].function_map;
  if (function.idx >= map.size() || map[function.idx] == U32_MAX) {
    // A function the summary names by symbol is another object's code,
    // and the merge reached nothing for it; a row that names it as a
    // body is a checker answer the lowering cannot honour.
    internal(diag::Span{},
             "a carried row names a body the summary does not carry");
    return ir::FunctionIdx::invalid();
  }
  return ir::FunctionIdx(map[function.idx]);
}

// The one report a spent name table gets, and the failed run that follows it.
// Both interning paths end here, so a run that fills the table says so once.
str::StringPoolId Lowerer::report_name_table_exhausted() {
  if (!name_table_exhausted_) {
    name_table_exhausted_ = true;
    const u32 index = bag.emit<i18n::Key::LowerNameTableExhausted>(
        DiagCode::NameTableExhausted, cur_span_);
    (void)index;
  }
  failed = true;
  return str::INVALID_STRING_POOL_ID;
}

str::StringPoolId Lowerer::intern_result(
    const std::optional<str::StringPoolId>& id) {
  if (id.has_value()) {
    return *id;
  }
  return report_name_table_exhausted();
}

str::StringPoolId Lowerer::intern_name(std::string_view name) {
  return intern_result(strings.try_intern_name(name));
}

str::StringPoolId Lowerer::intern_name_copied(std::string_view name) {
  return intern_result(strings.intern_name_copied(name));
}

str::StringPoolId Lowerer::intern_copied(std::string_view name) {
  return intern_result(strings.intern_copied(name));
}

str::StringPoolId Lowerer::intern(std::string_view bytes) {
  return intern_result(strings.try_intern(bytes));
}

const Lowerer::LocalIndex& Lowerer::local_index() const {
  if (!local_index_) {
    local_index_ = std::make_unique<LocalIndex>();
  }
  LocalIndex& index = *local_index_;
  for (usize i = index.indexed; i < locals.size(); ++i) {
    const Local& local = locals[i];
    index.by_reg.emplace(local.addr.idx, static_cast<u32>(i));
    index.by_key[local.name_key].push_back(static_cast<u32>(i));
  }
  index.indexed = locals.size();
  return index;
}

const Local* Lowerer::lookup_local_indexed(std::string_view name) const {
  const LocalIndex& index = local_index();
  const auto found = index.by_key.find(base::hash64(name));
  if (found == index.by_key.end()) {
    return nullptr;
  }
  for (const u32 index_at : found->second | std::views::reverse) {
    const Local& local = locals[index_at];
    if (base::same_name(local.name, name)) {
      return &local;
    }
  }
  return nullptr;
}

const Local* Lowerer::rooted_local(ast::ExprIdx place,
                                   bool through_deref) const {
  while (place.is_valid()) {
    const ast::ExprNode& node = ast.exprs[place];
    if (node.kind == ast::ExprKind::Field) {
      place = node.payload.get<ast::ExprField>().receiver;
    } else if (node.kind == ast::ExprKind::Index) {
      place = node.payload.get<ast::ExprIndex>().receiver;
    } else if (node.kind == ast::ExprKind::Deref && through_deref) {
      place = node.payload.get<ast::ExprDeref>().inner;
    } else {
      break;
    }
  }
  if (!place.is_valid() || ast.exprs[place].kind != ast::ExprKind::Path) {
    return nullptr;
  }
  const ast::Path& path =
      ast.paths[ast.exprs[place].payload.get<ast::ExprPath>().idx];
  if (path.segments.size() != 1) {
    return nullptr;
  }
  return lookup_local(path.segments[0].name);
}

bool Lowerer::carries_borrow_slow(ir::TypeIdx type) const {
  constexpr u8 BORROWS = 1;
  constexpr u8 NO_BORROW = 2;
  const usize index = type.idx;
  const bool borrows = carries_borrow_walk(type);
  const usize types = builder.types().size();
  if (index < types) {
    if (borrow_memo_.size() < types) {
      borrow_memo_.resize(types, 0);
    }
    borrow_memo_[index] = borrows ? BORROWS : NO_BORROW;
  }
  return borrows;
}

bool Lowerer::carries_borrow_walk(ir::TypeIdx type) const {
  if (type.idx < type_origins_.size() &&
      type_origins_[type.idx] != base::INVALID_IDX) {
    return carries_borrow(ir::TypeIdx(type_origins_[type.idx]));
  }
  const ir::TypeNode& node = builder.types()[type];
  switch (node.tag) {
    case ir::TypeTag::Ref:
    case ir::TypeTag::MutRef:
    case ir::TypeTag::Str:
    case ir::TypeTag::Slice: return true;
    case ir::TypeTag::Array:
      return carries_borrow(builder.array_types()[node.as_array()].element);
    case ir::TypeTag::Tuple:
      for (ir::TypeIdx element :
           builder.tuple_types()[node.as_tuple()].elements) {
        if (carries_borrow(element)) {
          return true;
        }
      }
      return false;
    case ir::TypeTag::Struct:
      for (ir::TypeIdx field :
           builder.struct_types()[node.as_struct()].fields) {
        if (carries_borrow(field)) {
          return true;
        }
      }
      return false;
    case ir::TypeTag::Enum: {
      for (ir::EnumVariantTypeIdx variant :
           builder.enum_types()[node.as_enum()].variants) {
        for (ir::TypeIdx field : builder.enum_variant_types()[variant].fields) {
          if (carries_borrow(field)) {
            return true;
          }
        }
      }
      return false;
    }
    default: return false;
  }
}

void Lowerer::record_borrow_of(ast::ExprIdx place) {
  const Local* local = rooted_local(place);
  if (local == nullptr) {
    return;
  }
  borrow_sources.push_back(static_cast<u32>(local - locals.data()));
}

void Lowerer::record_alias(const Local& local) {
  borrow_sources.insert(borrow_sources.end(), local.referents.begin(),
                        local.referents.end());
}

void Lowerer::record_place_alias(ast::ExprIdx place) {
  const Local* local = rooted_local(place);
  if (local != nullptr) {
    record_alias(*local);
  }
}

bool Lowerer::escapes_referent(ir::TypeIdx type,
                               diag::Span span,
                               ast::ExprIdx place,
                               std::span<const u32> sources) const {
  if (!carries_borrow(type)) {
    return false;
  }
  const Local* target = rooted_local(place);
  if (target == nullptr) {
    return false;
  }
  // Blocks are a stack: a local declared after the destination's is in
  // the destination's block or deeper, so its slot cannot outlive the
  // store it would receive.
  const auto target_index = static_cast<usize>(target - locals.data());
  // A borrowed capture names an outer place, so its extent is that
  // place's: the comparison orders (frame depth, index) pairs, and a
  // deeper frame lives less long than a shallower one.
  const auto rank = [&](usize index) {
    const Local& local = locals[index];
    if (local.outer_index != ~0u) {
      return std::pair<u32, u32>{local.outer_index >> 24,
                                 local.outer_index & 0xffffffu};
    }
    return std::pair<u32, u32>{frame_depth_, static_cast<u32>(index)};
  };
  const std::pair<u32, u32> target_rank = rank(target_index);
  for (u32 source : sources) {
    if (source >= locals.size() || rank(source) <= target_rank) {
      continue;
    }
    const std::string_view name = locals[source].name;
    const u32 index = name.empty()
                          ? bag.emit<i18n::Key::LowerTemporaryReferenceEscapes>(
                                DiagCode::TemporaryReferenceEscapes, span)
                          : bag.emit<i18n::Key::LowerBlockReferenceEscapes>(
                                DiagCode::BlockReferenceEscapes, span, name);
    (void)index;
    return true;
  }
  return false;
}

// A place handed out of a block reaches the locals the views it kept
// were taken of, and those slots end with the block that declares them,
// so the place would outlive a view it still names.
bool Lowerer::kept_view_escapes(ast::ExprIdx expr,
                                diag::Span span,
                                usize first) {
  // A read through a reference returns the pointee, not the frame slot
  // that holds it, and a place of a plain type cannot keep a view. The
  // expression's own type is what the caller hands out: indexing a
  // slice answers a plain element even though the slice root carries a
  // borrow.
  if (!carries_borrow(expr_type(expr))) {
    return false;
  }
  const Local* target = rooted_local(expr, /*through_deref=*/false);
  if (target == nullptr || !carries_borrow(target->type)) {
    return false;
  }
  const auto target_index = static_cast<usize>(target - locals.data());
  for (u32 referent : target->referents) {
    if (referent == target_index || referent < first ||
        referent >= locals.size() || locals[referent].is_param) {
      continue;
    }
    const std::string_view name = locals[referent].name;
    if (name.empty()) {
      bag.emit<i18n::Key::LowerTemporaryReferenceEscapes>(
          DiagCode::TemporaryReferenceEscapes, span);
    } else {
      bag.emit<i18n::Key::LowerBlockReferenceEscapes>(
          DiagCode::BlockReferenceEscapes, span, name);
    }
    return true;
  }
  return false;
}

// A call may leave an argument in storage it owns - `Vec::push` writes
// its element into the buffer - so a value that carries a borrow has to
// outlive the place the call borrows. `sources_from` is
// where the argument's loans start in `borrow_sources`.
bool Lowerer::check_kept_values(
    const std::vector<KeptValue>& values,
    const std::vector<ast::ExprIdx>& borrowed_places) {
  if (borrowed_places.empty()) {
    return false;
  }
  for (const KeptValue& value : values) {
    bool is_place = false;
    for (ast::ExprIdx place : borrowed_places) {
      is_place = is_place || place == value.expr;
    }
    if (is_place) {
      continue;
    }
    // A parameter written as a view or a reference is borrowed for the
    // call, so what it hands over is a pointee rather than a place of
    // the callee's. A user callee's view parameter may still be stored
    // where it outlives the call, which the callee's body settles; that
    // check waits for every body to have been lowered.
    if (value.borrowed_parameter) {
      if (value.callee.is_valid() && !item_is_staged(value.callee) &&
          carries_borrow(value.type)) {
        std::vector<std::pair<u32, std::string>> sources;
        for (usize i = value.sources_from; i < borrow_sources.size(); ++i) {
          const u32 source = borrow_sources[i];
          if (source >= locals.size()) {
            continue;
          }
          sources.emplace_back(source, std::string(locals[source].name));
        }
        if (!sources.empty()) {
          for (ast::ExprIdx place : borrowed_places) {
            const Local* target = rooted_local(place);
            if (target == nullptr) {
              continue;
            }
            pending_kept_checks_.push_back(
                KeptCheck{value.callee, value.param_index, value.type,
                          ast.exprs[value.expr].span,
                          static_cast<u32>(target - locals.data()), sources});
          }
        }
      }
      continue;
    }
    for (ast::ExprIdx place : borrowed_places) {
      if (check_kept_extent(value.type, ast.exprs[value.expr].span, place,
                            value.sources_from)) {
        return true;
      }
    }
  }
  note_kept_referents(values, borrowed_places);
  return false;
}

// The storage the call wrote into holds what it was handed, so a view
// left there names the local it was taken of from now on: the place
// reaches that local until something overwrites it.
void Lowerer::note_kept_referents(
    const std::vector<KeptValue>& values,
    const std::vector<ast::ExprIdx>& borrowed_places) {
  for (const KeptValue& value : values) {
    if (value.borrowed_parameter || !carries_borrow(value.type)) {
      continue;
    }
    for (ast::ExprIdx place : borrowed_places) {
      const Local* target = rooted_local(place);
      if (target == nullptr) {
        continue;
      }
      std::vector<u32>& referents = locals[target - locals.data()].referents;
      for (usize i = value.sources_from; i < borrow_sources.size(); ++i) {
        const u32 source = borrow_sources[i];
        if (std::find(referents.begin(), referents.end(), source) ==
            referents.end()) {
          referents.push_back(source);
        }
      }
    }
  }
}

bool Lowerer::check_kept_extent(ir::TypeIdx type,
                                diag::Span span,
                                ast::ExprIdx place,
                                usize sources_from) {
  if (sources_from >= borrow_sources.size()) {
    return false;
  }
  const std::span<const u32> sources(borrow_sources.data() + sources_from,
                                     borrow_sources.size() - sources_from);
  return escapes_referent(type, span, place, sources);
}

void Lowerer::note_referents(ir::TypeIdx type,
                             usize first,
                             usize sources_from) {
  if (!carries_borrow(type)) {
    return;
  }
  const std::span<const u32> sources(borrow_sources.data() + sources_from,
                                     borrow_sources.size() - sources_from);
  for (usize i = first; i < locals.size(); ++i) {
    locals[i].referents.assign(sources.begin(), sources.end());
  }
}

const analyzer::CheckedModule::StaticInfo* Lowerer::lookup_static(
    u32 mod,
    std::string_view name) const {
  if (const analyzer::CheckedModule::StaticInfo* info =
          analyzer::find_static(pkg.modules, pkg.tree, mod, name)) {
    return info;
  }
  // A use the block declares binds the const it names lexically, the
  // way it binds any value: the read reaches into the module the use
  // names, innermost block first.
  for (const auto& block : block_imports_ | std::views::reverse) {
    for (const analyzer::Import& import : block) {
      if (import.ns != analyzer::Namespace::Value || import.name != name) {
        continue;
      }
      if (const analyzer::CheckedModule::StaticInfo* info =
              analyzer::find_static(pkg.modules, pkg.tree, import.target_module,
                                    import.member)) {
        return info;
      }
    }
  }
  return nullptr;
}

// Binds the names the use statement imports, from the records the
// resolver left on the module. A statement the resolver refused binds
// nothing, the way the checker's binding does not.
void Lowerer::bind_block_use(u32 module, ast::StmtIdx stmt) {
  for (const analyzer::ScopedImport& record :
       pkg.tree.modules[module]->scoped_imports) {
    if (record.stmt == stmt) {
      block_imports_.back().push_back(record.import);
    }
  }
}

Val Lowerer::lower_static_ref(const analyzer::CheckedModule::StaticInfo& info,
                              const ir::TypeIdx* expected,
                              diag::Span span) {
  if (info.is_const && info.init.is_valid()) {
    // The declared type wins over the context: a `const` read is
    // always the type it was declared with.
    const ir::TypeIdx want =
        info.type.is_valid() ? info.type
                             : (expected != nullptr ? *expected : error_type());
    // A `-` before a literal is the literal's own sign, so the
    // initializer folds through the literal path as the digits
    // themselves do.
    ast::ExprIdx init = info.init;
    bool negate = false;
    if (ast.exprs[init].kind == ast::ExprKind::Unary) {
      const ast::ExprUnary& unary =
          ast.exprs[init].payload.get<ast::ExprUnary>();
      if (unary.op == ast::UnaryOp::Neg &&
          ast.exprs[unary.inner].kind == ast::ExprKind::Literal) {
        init = unary.inner;
        negate = true;
      }
    }
    if (ast.exprs[init].kind == ast::ExprKind::Literal) {
      return lower_literal(
          ast.exprs[init].payload.get<ast::ExprLiteral>().value,
          info.type.is_valid() ? &want : expected, negate);
    }
    // Anything else is a compile-time value: evaluate the
    // initializer and splice it.
    CompVal value;
    if (!comp_lowering_.evaluate_item(info.module, info.init, value)) {
      return Val{size_one, error_type(), false, false};
    }
    return comp_lowering_.materialize(value, span);
  }
  unsupported(span, "static item in lowering");
  return Val{size_one, error_type(), false, false};
}

// The records a body reads carry the key its check ran under. A body
// the checker checked at its definition site - a pinned inherent
// block's methods are concrete code whose self type happens to be an
// instantiation - carries the definition-site key, and the lowering
// that reaches it under an instantiation's own number reads the
// definition-site records the way the definition wrote them.
const analyzer::CheckedModule::CallTarget* Lowerer::call_target(
    ast::ExprIdx callee) const {
  if (const auto* found = pkg.modules[module].callee_of(callee, cur_inst_)) {
    return found;
  }
  if (cur_inst_ != analyzer::NO_INST && cur_inst_ != analyzer::PARAM_INST) {
    if (const auto* defined =
            pkg.modules[module].callee_of(callee, analyzer::NO_INST)) {
      return defined;
    }
    return pkg.modules[module].callee_of(callee, analyzer::PARAM_INST);
  }
  return nullptr;
}

const analyzer::CheckedModule::CallTarget* Lowerer::display_target(
    ast::ExprIdx arg) const {
  if (const auto* found =
          pkg.modules[module].display_target_of(arg, cur_inst_)) {
    return found;
  }
  if (cur_inst_ != analyzer::NO_INST && cur_inst_ != analyzer::PARAM_INST) {
    if (const auto* defined =
            pkg.modules[module].display_target_of(arg, analyzer::NO_INST)) {
      return defined;
    }
    return pkg.modules[module].display_target_of(arg, analyzer::PARAM_INST);
  }
  return nullptr;
}

const analyzer::CheckedModule::IndirectCall* Lowerer::indirect_call(
    ast::ExprIdx callee) const {
  if (const auto* found =
          pkg.modules[module].indirect_call_of(callee, cur_inst_)) {
    return found;
  }
  if (cur_inst_ != analyzer::NO_INST && cur_inst_ != analyzer::PARAM_INST) {
    if (const auto* defined =
            pkg.modules[module].indirect_call_of(callee, analyzer::NO_INST)) {
      return defined;
    }
    return pkg.modules[module].indirect_call_of(callee, analyzer::PARAM_INST);
  }
  return nullptr;
}

const analyzer::CheckedModule::ClosureFn* Lowerer::closure_fn(
    ast::ExprIdx expr) const {
  if (const auto* found = pkg.modules[module].closure_fn_of(expr, cur_inst_)) {
    return found;
  }
  if (cur_inst_ != analyzer::NO_INST && cur_inst_ != analyzer::PARAM_INST) {
    if (const auto* defined =
            pkg.modules[module].closure_fn_of(expr, analyzer::NO_INST)) {
      return defined;
    }
    return pkg.modules[module].closure_fn_of(expr, analyzer::PARAM_INST);
  }
  return nullptr;
}

const analyzer::CheckedModule::ClosureLit* Lowerer::closure_lit(
    ast::ExprIdx expr) const {
  if (const auto* found = pkg.modules[module].closure_of(expr, cur_inst_)) {
    return found;
  }
  if (cur_inst_ != analyzer::NO_INST && cur_inst_ != analyzer::PARAM_INST) {
    if (const auto* defined =
            pkg.modules[module].closure_of(expr, analyzer::NO_INST)) {
      return defined;
    }
    return pkg.modules[module].closure_of(expr, analyzer::PARAM_INST);
  }
  return nullptr;
}

std::vector<u32> Lowerer::comp_positions(ast::ItemIdx item) const {
  std::vector<u32> positions;
  if (!item.is_valid()) {
    return positions;
  }
  const ast::ItemNode& node = ast.items[item];
  if (node.kind != ast::ItemKind::Fn) {
    return positions;
  }
  const std::span<const ast::ItemFnParam> params =
      node.payload.get<ast::ItemFn>().params;
  for (u32 i = 0; i < static_cast<u32>(params.size()); ++i) {
    if (params[i].is_comp) {
      positions.push_back(i);
    }
  }
  return positions;
}

bool Lowerer::declares_borrow(ast::ItemIdx item,
                              usize index,
                              ir::TypeIdx param) const {
  if (item.is_valid() && ast.items[item].kind == ast::ItemKind::Fn) {
    const std::span<const ast::ItemFnParam> params =
        ast.items[item].payload.get<ast::ItemFn>().params;
    if (index < params.size() && params[index].type.is_valid()) {
      const ast::TypeKind kind = ast.types[params[index].type].kind;
      return kind == ast::TypeKind::Ref || kind == ast::TypeKind::Str;
    }
  }
  // A callee the tree does not declare, such as a closure's function
  // type, names the shape its parameter takes directly.
  const ir::TypeTag tag = tag_of(param);
  return is_ref_tag(tag) || tag == ir::TypeTag::Str;
}

bool Lowerer::item_is_staged(ast::ItemIdx item) const {
  if (!item.is_valid()) {
    return false;
  }
  return staged_files_.contains(static_cast<u32>(ast.items[item].span.file));
}

bool Lowerer::keeps_parameter(ast::ItemIdx item,
                              usize index,
                              ir::TypeIdx param) const {
  if (item_is_staged(item)) {
    // The library's own declarations decide: a str parameter it reads
    // or copies is not kept, a type parameter it stores by value is.
    return !declares_borrow(item, index, param);
  }
  return item_keeps_parameter(item.idx, static_cast<u32>(index));
}

bool Lowerer::item_keeps_parameter(u32 item_index, u32 index) const {
  const auto found = kept_params_.find(item_index);
  if (found != kept_params_.end() && found->second.count(index) != 0) {
    return true;
  }
  // A dispatch through a spec bound may reach any implementation, so the
  // declaration keeps what any of them keeps.
  for (u32 s = 0; s < static_cast<u32>(pkg.specs.size()); ++s) {
    if (pkg.specs[s].item.idx != item_index) {
      continue;
    }
    const auto bodies = spec_body_items_.find(s);
    if (bodies != spec_body_items_.end()) {
      for (u32 body_item : bodies->second) {
        const auto impl = kept_params_.find(body_item);
        if (impl != kept_params_.end() && impl->second.count(index) != 0) {
          return true;
        }
      }
    }
    for (const analyzer::CheckedModule& mod : pkg.modules) {
      for (const analyzer::CheckedModule::MethodInfo& method : mod.methods) {
        if (method.spec != s || !method.item.is_valid()) {
          continue;
        }
        const auto impl = kept_params_.find(method.item.idx);
        if (impl != kept_params_.end() && impl->second.count(index) != 0) {
          return true;
        }
      }
    }
  }
  return false;
}

bool Lowerer::parameter_of(ast::ExprIdx expr, u32& out) const {
  const Local* local = rooted_local(expr);
  if (local == nullptr || !local->is_param) {
    return false;
  }
  const auto found =
      param_of_local_.find(static_cast<u32>(local - locals.data()));
  if (found == param_of_local_.end()) {
    return false;
  }
  out = found->second;
  return true;
}

void Lowerer::parameter_loans(ast::ExprIdx expr, std::vector<u32>& out) {
  const ir::TypeIdx type = expr_type(expr);
  if (!type.is_valid() || !carries_borrow(type)) {
    return;
  }
  u32 param = 0;
  if (parameter_of(expr, param)) {
    if (std::find(out.begin(), out.end(), param) == out.end()) {
      out.push_back(param);
    }
    return;
  }
  const ast::ExprNode& node = ast.exprs[expr];
  switch (node.kind) {
    case ast::ExprKind::Tuple:
      for (ast::ExprIdx element : node.payload.get<ast::ExprTuple>().elements) {
        parameter_loans(element, out);
      }
      return;
    case ast::ExprKind::Array: {
      const ast::ExprArray& array = node.payload.get<ast::ExprArray>();
      for (ast::ExprIdx element : array.elements) {
        parameter_loans(element, out);
      }
      if (array.repeat.is_valid()) {
        parameter_loans(array.repeat, out);
      }
      return;
    }
    case ast::ExprKind::Struct:
      for (const ast::ExprFieldInit& field :
           node.payload.get<ast::ExprStruct>().init) {
        parameter_loans(field.value, out);
      }
      return;
    default: return;
  }
}

void Lowerer::record_keep_edges(
    const std::vector<KeptValue>& values,
    const std::vector<ast::ExprIdx>& borrowed_places) {
  if (!cur_item_.is_valid()) {
    return;
  }
  // The store outlives the call only where the callee writes into the
  // caller's storage, which a parameter-rooted place is.
  bool destination_escapes = false;
  for (ast::ExprIdx place : borrowed_places) {
    u32 ignored = 0;
    destination_escapes = destination_escapes || parameter_of(place, ignored);
  }
  if (!destination_escapes) {
    return;
  }
  for (const KeptValue& value : values) {
    if (!carries_borrow(value.type)) {
      continue;
    }
    std::vector<u32> caller_params;
    parameter_loans(value.expr, caller_params);
    for (u32 caller_param : caller_params) {
      if (item_is_staged(value.callee)) {
        if (!declares_borrow(value.callee, value.param_index, value.type)) {
          kept_params_[cur_item_.idx].insert(caller_param);
        }
      } else if (value.callee.is_valid()) {
        keep_edges_.push_back(
            {value.callee.idx, value.param_index, cur_item_.idx, caller_param});
      }
    }
  }
}

void Lowerer::finish_kept_checks() {
  // A call into a user function may keep its argument; the callee's own
  // body is what settles it, and a keep propagates through every call
  // that stores it into caller-owned storage.
  bool changed = true;
  while (changed) {
    changed = false;
    for (const KeptEdge& edge : keep_edges_) {
      if (!item_keeps_parameter(edge.callee_item, edge.callee_param)) {
        continue;
      }
      if (kept_params_[edge.caller_item].insert(edge.caller_param).second) {
        changed = true;
      }
    }
  }
  for (const KeptCheck& check : pending_kept_checks_) {
    if (!keeps_parameter(check.callee, check.param_index, check.type)) {
      continue;
    }
    for (const auto& entry : check.sources) {
      if (entry.first <= check.target_index) {
        continue;
      }
      if (entry.second.empty()) {
        bag.emit<i18n::Key::LowerTemporaryReferenceEscapes>(
            DiagCode::TemporaryReferenceEscapes, check.span);
      } else {
        bag.emit<i18n::Key::LowerBlockReferenceEscapes>(
            DiagCode::BlockReferenceEscapes, check.span, entry.second);
      }
      break;
    }
  }
  pending_kept_checks_.clear();
  keep_edges_.clear();
}

void Lowerer::comp_key_into(std::string& key, const CompValue& value) {
  switch (value.tag) {
    case CompValue::Tag::Void: key += "v;"; return;
    case CompValue::Tag::Int:
      key += "i" + std::to_string(value.int_value) + ";";
      return;
    case CompValue::Tag::Bool: key += value.bool_value ? "t;" : "f;"; return;
    case CompValue::Tag::Float: {
      // The IEEE bits name the value exactly; decimal digits of the
      // value itself would round and could collide with a neighbour.
      key += "d" + std::to_string(std::bit_cast<u64>(value.float_value)) + ";";
      return;
    }
    case CompValue::Tag::Str: {
      const std::string_view bytes = comp::string_bytes(value, strings);
      key += "s" + std::to_string(bytes.size()) + ":";
      key += bytes;
      key.push_back(';');
      return;
    }
    case CompValue::Tag::Tuple:
      key += "t(";
      for (const CompValue& field : value.fields) {
        comp_key_into(key, field);
      }
      key += ");";
      return;
    case CompValue::Tag::Array:
      key += "A(";
      for (const CompValue& field : value.fields) {
        comp_key_into(key, field);
      }
      key += ");";
      return;
    case CompValue::Tag::Struct:
      key += "S(";
      for (const CompValue& field : value.fields) {
        comp_key_into(key, field);
      }
      key += ");";
      return;
    case CompValue::Tag::Enum:
      key += "e" + std::to_string(value.variant) + "(";
      for (const CompValue& field : value.fields) {
        comp_key_into(key, field);
      }
      key += ");";
      return;
    case CompValue::Tag::Variadic:
      key += "V(";
      for (ir::TypeIdx type : value.slot_types) {
        key += std::to_string(type.idx) + ",";
      }
      key += ");";
      return;
    case CompValue::Tag::RuntimeSlot:
      key += "r" + std::to_string(value.int_value) + ";";
      return;
  }
}

namespace {

// Appends `value` in decimal and then `separator`, the form a key records an
// index in. A key is built at every call site, so the digits go to a buffer
// that is handed over once: growing the string a character at a time paid the
// bookkeeping of an append for each one.
}  // namespace

void Lowerer::append_index(std::string& out, u32 value, char separator) {
  // A u32 in decimal takes at most ten digits, and the separator one more.
  char digits[11];
  char* const last = std::to_chars(digits, digits + 10, value).ptr;
  *last = separator;
  out.append(digits, static_cast<usize>(last + 1 - digits));
}

// The signature does not identify an instantiation: two of them can
// share parameters and result while differing only inside the body,
// as `size_of::<T>()` reads it. The instance index is part of the key.
void Lowerer::fn_key(std::string& key,
                     ast::ItemIdx item,
                     const std::vector<ir::TypeIdx>& params,
                     ir::TypeIdx ret,
                     u32 inst,
                     std::span<const CompVal> comp_args,
                     std::span<const ir::TypeIdx> extra_generics) {
  // The indices travel as four bytes each: a key is written at every call
  // site and read by nothing, so the digits it used to spell are work for a
  // comparison that never looks at them. The opening word says where the
  // indices end, which is what keeps the comp arguments that trail them from
  // sliding into their place. The byte order is the host's, and never leaves
  // the run that built the key.
  const usize prefix = (4 + params.size()) * sizeof(u32);
  key.resize(prefix);
  char* cursor = key.data();
  const auto put_index = [&cursor](u32 value) {
    std::memcpy(cursor, &value, sizeof value);
    cursor += sizeof value;
  };
  put_index(static_cast<u32>(prefix));
  put_index(item.idx);
  put_index(inst);
  for (ir::TypeIdx param : params) {
    put_index(param.idx);
  }
  put_index(ret.idx);
  for (const CompVal& arg : comp_args) {
    comp_key_into(key, arg.value);
  }
  // A method's own type arguments may appear nowhere in its signature
  // (`size_of::<U>()` in the body), so they are part of the key.
  for (ir::TypeIdx arg : extra_generics) {
    key.push_back('g');
    append_index(key, arg.idx, ';');
  }
}

// The function table and its key index grow to the package's function
// count, which the checked package already carries: sizing them once keeps
// every append from re-homing the entries a block of functions added
// before.
void Lowerer::reserve_fn_tables() {
  usize functions = 0;
  for (const analyzer::CheckedModule& checked : pkg.modules) {
    functions += checked.functions.size();
  }
  const usize bound = std::min(functions + pkg.fn_insts.size(), max_functions);
  fns.reserve(bound);
  fn_by_key_.reserve(bound);
}

bool Lowerer::fn_budget_available(diag::Span span) {
  if (fns.size() < max_functions) {
    return true;
  }
  const u32 index = bag.emit<i18n::Key::LowerFunctionBudgetExhausted>(
      DiagCode::FunctionBudgetExhausted, span);
  (void)index;
  failed = true;
  return false;
}

// Whether a type names an `ir::TypeTag::Param` where a signature can
// see one: the arguments of a nominal instance, a reference's
// pointee, a sequence's element, a tuple's parts. Fields are not
// walked: a signature names its types, and a parameter reaches one
// through an argument the source wrote.
static bool mentions_param_slow(const ir::StorageState& state,
                                ir::TypeIdx type,
                                std::vector<u8>& memo);

// The same few signature types are asked about at every call site, so the
// memo hit sits here and the walk behind the first question stays out of
// line.
[[gnu::always_inline]] static bool mentions_param(const ir::StorageState& state,
                                                  ir::TypeIdx type,
                                                  std::vector<u8>& memo) {
  constexpr u8 MENTIONS = 1;
  const usize index = type.idx;
  if (index < memo.size()) {
    const u8 held = memo[index];
    if (held != 0) {
      return held == MENTIONS;
    }
  }
  return mentions_param_slow(state, type, memo);
}

static bool mentions_param_slow(const ir::StorageState& state,
                                ir::TypeIdx type,
                                std::vector<u8>& memo) {
  constexpr u8 MENTIONS = 1;
  constexpr u8 CLEAR = 2;
  if (!type.is_valid() || type.idx >= state.types.size()) {
    return false;
  }
  const ir::TypeNode& node = state.types[type];
  using T = ir::TypeTag;
  bool answer = false;
  switch (node.tag) {
    case T::Param: answer = true; break;
    case T::Ref:
    case T::MutRef:
    case T::RawPtr:
    case T::RawMutPtr:
      answer =
          mentions_param(state, state.ref_types[node.as_ref()].pointee, memo);
      break;
    case T::Array:
      answer = mentions_param(state, state.array_types[node.as_array()].element,
                              memo);
      break;
    case T::Slice:
      answer = mentions_param(state, state.slice_types[node.as_slice()].element,
                              memo);
      break;
    case T::Tuple:
      for (ir::TypeIdx element : state.tuple_types[node.as_tuple()].elements) {
        if (mentions_param(state, element, memo)) {
          answer = true;
          break;
        }
      }
      break;
    case T::Func: {
      const ir::FuncType& shape = state.func_types[node.as_func()];
      for (ir::TypeIdx param : shape.params) {
        if (mentions_param(state, param, memo)) {
          answer = true;
          break;
        }
      }
      if (!answer) {
        answer = mentions_param(state, shape.ret, memo);
      }
      break;
    }
    case T::Struct:
      for (ir::TypeIdx arg : state.struct_types[node.as_struct()].params) {
        if (mentions_param(state, arg, memo)) {
          answer = true;
          break;
        }
      }
      break;
    case T::Enum:
      for (ir::TypeIdx arg : state.enum_types[node.as_enum()].params) {
        if (mentions_param(state, arg, memo)) {
          answer = true;
          break;
        }
      }
      break;
    default: break;
  }
  if (type.idx >= memo.size()) {
    memo.resize(type.idx + 1, 0);
  }
  memo[type.idx] = answer ? MENTIONS : CLEAR;
  return answer;
}

static bool signature_names_param(const ir::StorageState& state,
                                  const std::vector<ir::TypeIdx>& params,
                                  ir::TypeIdx ret,
                                  ir::TypeIdx owner,
                                  std::vector<u8>& memo) {
  if (mentions_param(state, ret, memo) || mentions_param(state, owner, memo)) {
    return true;
  }
  for (const ir::TypeIdx param : params) {
    if (mentions_param(state, param, memo)) {
      return true;
    }
  }
  return false;
}

bool Lowerer::signature_mentions_param(const std::vector<ir::TypeIdx>& params,
                                       ir::TypeIdx ret,
                                       ir::TypeIdx owner) const {
  std::vector<u8> memo;
  return signature_names_param(builder.state(), params, ret, owner, memo);
}

// Enqueues lowering work on first encounter, so a recursive call sees
// the reserved index and the body may reference itself.
ir::FunctionIdx Lowerer::fn_index(u32 mod,
                                  ast::ItemIdx item,
                                  std::string_view name,
                                  const std::vector<ir::TypeIdx>& params,
                                  ir::TypeIdx ret,
                                  u32 inst,
                                  std::vector<CompVal> comp_args,
                                  ir::SymbolKind kind,
                                  std::span<const ir::TypeIdx> extra_generics,
                                  ir::TypeIdx owner,
                                  bool parametric) {
  // A signature that names a type parameter belongs to the
  // definition-site check, and only the parametric body itself or the
  // specialization pass may lower one. A row that gets here
  // means the isolation broke: the failure is loud rather than a Param
  // type at a backend.
  if (!parametric &&
      signature_names_param(builder.state(), params, ret, owner, param_memo_)) {
    internal(diag::Span{}, "a parametric signature reached lowering");
    return ir::FunctionIdx(base::INVALID_IDX);
  }
  fn_key(fn_key_scratch_, item, params, ret, inst, comp_args, extra_generics);
  const std::string_view key = fn_key_scratch_;
  const auto found = fn_by_key_.find(key);
  if (found != fn_by_key_.end()) {
    const ir::FunctionIdx existing(found->second);
    if (parametric) {
      parametric_fn_by_item_.emplace(item.idx, existing);
    }
    return existing;
  }
  const diag::Span span = item.is_valid() ? ast.items[item].span : cur_span_;
  if (!fn_budget_available(span)) {
    return ir::FunctionIdx(base::INVALID_IDX);
  }
  const ir::FunctionIdx idx(static_cast<u32>(fns.size()));
  fn_by_key_.emplace(std::string(key), idx.idx);
  FnEntry entry;
  entry.item = item;
  entry.idx = idx;
  entry.mod = mod;
  entry.name = std::string(name);
  // The caller's bytes are the source's, so the name is recorded as a view:
  // the gather interns it once the work list is built, and until then the
  // entry's copy is only what the profile scopes read.
  ir::SymbolTable::record(name_bins_.front(), name, /*stable=*/true, idx.idx);
  entry.params = params;
  entry.ret = ret;
  entry.inst = inst;
  entry.kind = kind;
  entry.inline_kind =
      item.is_valid() && ast.items[item].kind == ast::ItemKind::Fn
          ? static_cast<ir::InlineKind>(
                ast.items[item].payload.get<ast::ItemFn>().inline_kind)
          : ir::InlineKind::None;
  if (item.is_valid() && ast.items[item].kind == ast::ItemKind::Fn) {
    const ast::ItemFn& decl = ast.items[item].payload.get<ast::ItemFn>();
    entry.c_export = decl.is_extern_c && decl.generic.empty();
    entry.never_mangled =
        decl.mangle == ast::MangleKind::Never && decl.generic.empty();
  }
  entry.owner = owner;
  if (parametric) {
    entry.parametric = true;
    // The parametric body is named by the parameters it is checked
    // against: the `Param` nodes its item declared.
    entry.generics.assign(extra_generics.begin(), extra_generics.end());
  } else {
    // A generic body is named by the arguments it was instantiated
    // with. A method's arguments come from the type it was
    // instantiated on; a generic free function's from the signature it
    // registered.
    if (inst != analyzer::NO_INST && inst < pkg.generic_insts.size()) {
      const ir::TypeIdx self = pkg.generic_insts[inst];
      if (self.is_valid()) {
        entry.generics = nominal_arguments(self);
      }
    }
    if (entry.generics.empty()) {
      entry.generics = fn_args_for(item, inst);
    }
    // A method's own type arguments join the symbol after the ones its
    // receiver supplied.
    for (ir::TypeIdx arg : extra_generics) {
      entry.generics.push_back(arg);
    }
  }
  entry.comp_args = std::move(comp_args);
  reserve_function_row(entry, entry.params);
  fns.push_back(std::move(entry));
  worklist_.push_back(fns.size() - 1);
  if (parametric) {
    parametric_fn_by_item_.emplace(item.idx, idx);
  }
  return idx;
}

// Creates the row a reservation names: the meta the publish would
// otherwise build, minus the name the gather interns later. Every
// function's index is therefore decided when it is reserved, so a clone
// or a synthesized body created between the reservation and the publish
// cannot take the index the entry expects.
void Lowerer::reserve_function_row(const FnEntry& entry,
                                   std::span<const ir::TypeIdx> params) {
  const std::vector<u32> comp = comp_positions(entry.item);
  ir::TypeSeq kept;
  usize comp_at = 0;
  for (usize i = 0; i < params.size(); ++i) {
    if (comp_at < comp.size() && comp[comp_at] == i) {
      ++comp_at;
      continue;
    }
    kept.push(storage_copy(params[i]));
  }
  ir::TypeSeq generics;
  for (const ir::TypeIdx arg : entry.generics) {
    generics.push(storage_copy(arg));
  }
  const ir::FunctionIdx row = builder.function(
      {.meta = {.return_type = entry.ret,
                .param_types = kept.finish(),
                .name = str::INVALID_STRING_POOL_ID,
                .path = intern_name(pkg.tree.modules[entry.mod]->path),
                .kind = entry.kind,
                .c_export = entry.c_export,
                .never_mangled = entry.never_mangled,
                .generics = generics.finish(),
                .owner = entry.owner,
                .inline_kind = entry.inline_kind},
       .blocks = {}});
  DCHECK(row.idx == entry.idx.idx);
  (void)row;
}

ir::FunctionIdx Lowerer::reserve_body_function(ir::FunctionMeta meta) {
  const ir::FunctionIdx idx(static_cast<u32>(fns.size()));
  const ir::FunctionIdx row =
      builder.function(ir::Function{.meta = meta, .blocks = {}});
  DCHECK(row.idx == idx.idx);
  (void)row;
  FnEntry entry;
  entry.idx = idx;
  entry.name = std::string(strings.get(meta.name));
  entry.ret = meta.return_type;
  fns.push_back(std::move(entry));
  return idx;
}

// Reserves (or finds) the function a closure body compiles to.
// The environment arrives first, then the closure's parameters,
// so every closure value calls the same way whether its code came
// from a literal or a coerced plain function. Deduplication covers
// the module, the expression, the signature, and the instantiation
// a generic context checked it under: the same closure over
// different type arguments still compiles apart.
ir::FunctionIdx Lowerer::closure_fn_index(
    u32 mod,
    ast::ExprIdx key,
    const std::vector<ir::TypeIdx>& params,
    ir::TypeIdx ret,
    u32 inst,
    ir::TypeIdx env) {
  const ClosureKey lookup{mod, key.idx, inst};
  const auto found = closures_by_key_.find(lookup);
  if (found != closures_by_key_.end()) {
    for (const u32 candidate : found->second) {
      const FnEntry& entry = fns[candidate];
      if (entry.ret.idx != ret.idx ||
          entry.params.size() != params.size() + 1) {
        continue;
      }
      bool match = true;
      for (usize i = 0; match && i < params.size(); ++i) {
        match = entry.params[i + 1].idx == params[i].idx;
      }
      if (match) {
        return entry.idx;
      }
    }
  }
  const diag::Span closure_span =
      key.is_valid() ? ast.exprs[key.idx].span : cur_span_;
  if (!fn_budget_available(closure_span)) {
    return ir::FunctionIdx(base::INVALID_IDX);
  }
  const ir::FunctionIdx idx(static_cast<u32>(fns.size()));
  FnEntry entry;
  entry.closure = key;
  entry.idx = idx;
  entry.mod = mod;
  entry.name = "closure$" + std::to_string(idx.idx);
  // A synthesized name has no source bytes to point at, so it waits in the
  // deque for the gather, which copies it into the table.
  synth_names_.push_back(entry.name);
  ir::SymbolTable::record(name_bins_.front(), synth_names_.back(),
                          /*stable=*/false, idx.idx);
  // The environment arrives as a reference to the tuple the
  // creation site built; a closure without captures keeps the
  // opaque pointer the call convention always passes first.
  entry.params.push_back(env.is_valid() ? env
                                        : builder.primitive(ir::TypeTag::Ptr));
  for (ir::TypeIdx param : params) {
    entry.params.push_back(param);
  }
  entry.ret = ret;
  entry.inst = inst;
  entry.kind = ir::SymbolKind::Free;
  reserve_function_row(entry, entry.params);
  fns.push_back(std::move(entry));
  worklist_.push_back(fns.size() - 1);
  if (found != closures_by_key_.end()) {
    found->second.push_back(idx.idx);
  } else {
    closures_by_key_.emplace(lookup, std::vector<u32>{idx.idx});
  }
  return idx;
}

// The function a builtin's `Display` dispatch answers with: the inline
// expansion for one value, once per type. The signature is the spec
// method's own, so a call passes the receiver and the view it already
// holds. The body is emitted where it is asked for, the way a
// specialization is: the call that wants it runs between body
// lowerings.
ir::FunctionIdx Lowerer::display_fn_for(ir::TypeIdx type) {
  const auto found = display_fn_by_type_.find(type.idx);
  if (found != display_fn_by_type_.end()) {
    return ir::FunctionIdx(found->second);
  }
  const ir::TypeIdx u8_ty = builder.primitive(ir::TypeTag::U8);
  const ir::TypeIdx usize_ty = usize_type();
  const ir::TypeIdx self_ty = builder.reference_type(type, false);
  const ir::TypeIdx view_ty =
      builder.reference_type(builder.slice_type(u8_ty), true);
  ir::TypeSeq params;
  params.push(storage_copy(self_ty));
  params.push(storage_copy(view_ty));
  ir::TypeSeq generics;
  generics.push(storage_copy(type));
  const std::string name =
      "display$" + std::to_string(builder.state().functions.size());
  const ir::FunctionIdx fn =
      reserve_body_function({.return_type = usize_ty,
                             .param_types = params.finish(),
                             .name = intern_name_copied(name),
                             .path = str::EMPTY_STRING_ID,
                             .kind = ir::SymbolKind::Free,
                             .generics = generics.finish()});
  display_fn_by_type_.emplace(type.idx, fn.idx);
  builder.add_synthetic_function(fn);
  lower_display_fn(fn, type, self_ty, view_ty);
  return failed ? ir::FunctionIdx::invalid() : fn;
}

ir::TypeIdx Lowerer::closure_env_type(
    const std::vector<analyzer::CheckedModule::ClosureLit::Capture>& captures) {
  // A tuple's element range must be consecutive slots, so every field
  // type is resolved first and only then appended as a copy, the way
  // the checker does for the tuple types it builds: interning a
  // reference between appends would break the run.
  std::vector<ir::TypeIdx> fields;
  fields.reserve(captures.size());
  for (const analyzer::CheckedModule::ClosureLit::Capture& capture : captures) {
    fields.push_back(
        capture.mode == ast::CaptureMode::Move
            ? capture.type
            : builder.reference_type(capture.type,
                                     capture.mode == ast::CaptureMode::Mut));
  }
  ir::TypeSeq seq;
  for (ir::TypeIdx field : fields) {
    seq.push(storage_copy(field));
  }
  return builder.tuple_type(seq.finish());
}

// The literal a closure nominal names: its function type, and the code
// a value of the type calls. The scan runs once per type, because the
// call site and the creation site may sit in different modules.
const Lowerer::ClosureEntry* Lowerer::closure_entry(ir::TypeIdx type) {
  const auto entry = closure_entry_by_type_.find(type.idx);
  if (entry != closure_entry_by_type_.end()) {
    return &closure_entries_[entry->second];
  }
  if (!closure_literals_indexed_) {
    closure_literals_indexed_ = true;
    for (u32 m = 0; m < static_cast<u32>(pkg.modules.size()); ++m) {
      for (u32 c = 0; c < pkg.modules[m].closures.size(); ++c) {
        closure_lit_by_type_.emplace(pkg.modules[m].closures[c].self_type.idx,
                                     std::pair<u32, u32>{m, c});
      }
    }
  }
  const auto lit_at = closure_lit_by_type_.find(type.idx);
  if (lit_at == closure_lit_by_type_.end()) {
    return nullptr;
  }
  const auto [m, c] = lit_at->second;
  const analyzer::CheckedModule::ClosureLit& lit = pkg.modules[m].closures[c];
  if (!lit.func_type.is_valid() || tag_of(lit.func_type) != ir::TypeTag::Func) {
    return nullptr;
  }
  std::vector<ir::TypeIdx> params;
  const ir::FuncType& shape =
      builder.state()
          .func_types[builder.state().types[lit.func_type].as_func()];
  params.reserve(shape.params.size());
  for (ir::TypeIdx param : shape.params) {
    params.push_back(param);
  }
  const ir::TypeIdx env_ty = closure_env_type(lit.captures);
  const ir::TypeIdx env_ref_ty = lit.captures.empty()
                                     ? ir::TypeIdx::invalid()
                                     : builder.reference_type(env_ty, false);
  const ir::FunctionIdx fn =
      closure_fn_index(m, lit.expr, params, shape.ret, lit.inst, env_ref_ty);
  closure_entries_.push_back(ClosureEntry{type, lit.func_type, fn});
  closure_entry_by_type_.emplace(type.idx, closure_entries_.size() - 1);
  return &closure_entries_.back();
}

bool Lowerer::closure_has_code(const ClosureEntry* entry) const {
  return entry != nullptr && entry->fn.is_valid() &&
         tag_of(entry->func) == ir::TypeTag::Func;
}

// The view of a closure value: the code the literal registered and a
// pointer to the environment the value owns, which sits at the
// nominal's first field, so the value's own address is that pointer.
Val Lowerer::closure_view(Val value) {
  const ClosureEntry* closure = closure_entry(value.type);
  if (!closure_has_code(closure)) {
    internal(cur_span_, "closure view without code");
    return Val{size_one, error_type(), false, false};
  }
  const ir::TypeIdx ptr_ty = builder.primitive(ir::TypeTag::Ptr);
  const ir::TypeIdx code_ty = builder.primitive(ir::TypeTag::Function);
  Val place = value.address ? value : address_of(value);
  if (failed) {
    return Val{size_one, error_type(), false, false};
  }
  const ir::RegisterIdx addr =
      emit(ir::Opcode::Alloca, closure->func, {size_one});
  const ir::RegisterIdx code_field =
      emit(ir::Opcode::GetElementPtr, code_ty,
           {to_operand(addr, closure->func), zero_i32, index_operand(0)});
  emit_void(ir::Opcode::Store,
            {builder.operand(ir::Operand::from_function(closure->fn, code_ty)),
             to_operand(code_field, code_ty)});
  const ir::RegisterIdx env_field =
      emit(ir::Opcode::GetElementPtr, ptr_ty,
           {to_operand(addr, closure->func), zero_i32, index_operand(1)});
  emit_void(ir::Opcode::Store, {place.op, to_operand(env_field, ptr_ty)});
  if (failed) {
    return Val{size_one, error_type(), false, false};
  }
  return Val{to_operand(addr, closure->func), closure->func, true, false};
}

std::vector<ir::TypeIdx> Lowerer::nominal_arguments(ir::TypeIdx type) const {
  const ir::TypeNode& node = builder.state().types[type.idx];
  ir::TypeIdxRange params{};
  if (node.tag == ir::TypeTag::Struct) {
    params = builder.state().struct_types[node.as_struct()].params;
  } else if (node.tag == ir::TypeTag::Enum) {
    params = builder.state().enum_types[node.as_enum()].params;
  } else {
    return {};
  }
  std::vector<ir::TypeIdx> args;
  args.reserve(params.size());
  for (u32 i = 0; i < params.size(); ++i) {
    args.emplace_back(params.head().idx + i);
  }
  return args;
}

std::vector<ir::TypeIdx> Lowerer::receiver_type_args(ir::TypeIdx type) const {
  const ir::TypeNode& node = builder.state().types[type];
  if (node.tag == ir::TypeTag::Slice) {
    return {builder.state().slice_types[node.as_slice()].element};
  }
  return nominal_arguments(type);
}

std::vector<ir::TypeIdx> Lowerer::fn_args_for(ast::ItemIdx item,
                                              u32 inst) const {
  // The key is what separates two instantiations of one function; the
  // first-instance fallback only serves an entry that carries none.
  const auto found =
      fn_args_by_item_.find((static_cast<u64>(item.idx) << 32) | inst);
  if (found != fn_args_by_item_.end()) {
    return pkg.fn_insts[found->second].args;
  }
  const auto first = first_fn_args_by_item_.find(item.idx);
  if (first != first_fn_args_by_item_.end()) {
    return pkg.fn_insts[first->second].args;
  }
  return {};
}

// NO_INST when the type is not a generic instantiation.
u32 Lowerer::generic_inst_index(ir::TypeIdx type) const {
  const auto found = generic_insts_.find(type.idx);
  return found == generic_insts_.end() ? analyzer::NO_INST : found->second;
}

// Lowering context of a call target: the instantiation its body was
// checked under, and so the context its side-table reads use.
// `target->inst` records the caller's context instead.
u32 Lowerer::callee_inst(
    const analyzer::CheckedModule::CallTarget* target) const {
  if (target == nullptr) {
    return analyzer::NO_INST;
  }
  if (target->is_method) {
    const analyzer::CheckedModule& def = pkg.modules[target->module];
    if (target->index >= def.methods.size()) {
      return analyzer::NO_INST;
    }
    const analyzer::CheckedModule::MethodInfo& info =
        def.methods[target->index];
    // A method with its own type arguments carries the instantiation
    // its body was checked under; a plain method's is its receiver's.
    return info.method_inst != analyzer::NO_INST
               ? info.method_inst
               : generic_inst_index(info.self_type);
  }
  const analyzer::CheckedModule& def = pkg.modules[target->module];
  if (target->index >= def.functions.size()) {
    return analyzer::NO_INST;
  }
  return def.functions[target->index].inst;
}

// A copy the lowering interns carries the same origin link the
// checker's copies do, or the origin-based lookups - the destructor
// tables, the owner scans - cannot name the declaration a copy came
// from and answer as if it owned nothing.
ir::TypeIdx Lowerer::storage_copy(ir::TypeIdx type) {
  const ir::TypeIdx copy = builder.ref_type(type);
  if (copy.idx >= type_origins_.size()) {
    type_origins_.resize(copy.idx + 1, base::INVALID_IDX);
  }
  if (type_origins_[copy.idx] == base::INVALID_IDX) {
    type_origins_[copy.idx] = type.idx;
  }
  // A copy carries the mark of what it came from, the way the
  // checker's copies do.
  if (type.idx < pkg.not_movable.size() && pkg.not_movable[type.idx] != 0) {
    if (pkg.not_movable.size() <= copy.idx) {
      pkg.not_movable.resize(copy.idx + 1, 0);
    }
    pkg.not_movable[copy.idx] = 1;
  }
  return copy;
}

const analyzer::CheckedModule::StructInfo* Lowerer::struct_info(
    ir::TypeIdx type) const {
  const ir::TypeIdx origin = canonical_type(type);
  const auto found = structs_.find(origin.idx);
  return found == structs_.end() ? nullptr : found->second;
}

void Lowerer::begin_body() {
  body_def_span_ = {};
  current_scope_ = NO_SCOPE;
  body_fn_ = ir::FunctionIdx::invalid();
  reset_locals();
  local_index_.reset();
  ownership_.clear();
  end_sites_.clear();
  record_seq_ = 0;
  end_exempt_ = base::INVALID_IDX;
  comp_scope_.clear();
  fn_blocks_.clear();
  streams_.clear();
  stream_last_.clear();
  block_next_ = static_cast<u32>(builder.state().blocks.size());
  fn_block_base_ = block_next_;
  break_targets_.clear();
  continue_targets_.clear();
  pending_params_.clear();
  cur_item_ = ast::ItemIdx::invalid();
  param_of_local_.clear();
}

void Lowerer::lower_fn(const FnEntry& entry) {
  if (entry.closure.is_valid()) {
    lower_closure_fn(entry);
    return;
  }
  const u32 mod = entry.mod;
  module = mod;
  cur_inst_ = entry.inst;
  begin_body();
  body_fn_ = entry.idx;
  cur_item_ = entry.item;
  frame_depth_ = 0;

  const ast::ItemNode& item = ast.items[entry.item];
  const ast::ItemFn& fn = item.payload.get<ast::ItemFn>();
  if (!entry.item.is_valid() || !fn.body.is_valid()) {
    internal(!entry.item.is_valid() ? diag::Span{} : item.span,
             "function without body");
    return;
  }
  const std::vector<u32> comp = comp_positions(entry.item);
  variadic_slots_.clear();
  const bool variadic = !fn.params.empty() && fn.params.back().is_variadic;
  switch_to(reserve_block());
  cur_span_ = fn.name.span;
  body_def_span_ = fn.name.span;
  // Entry block parameters arrive in declaration order, skipping
  // comp parameters (their values ride the specialization).
  ir::BlockParamSeq param_seq;
  usize comp_at = 0;
  for (usize i = 0; i < entry.params.size() && !failed; ++i) {
    if (comp_at < comp.size() && comp[comp_at] == i) {
      ++comp_at;
      continue;
    }
    const ir::RegisterIdx reg = claim_reg();
    builder.reg({.type = entry.params[i],
                 .def_idx = ir::InstructionIdx(base::INVALID_IDX)});
    param_seq.push(builder.block_param({.type = entry.params[i], .reg = reg}));
    pending_params_.push_back(reg);
  }
  pending_block_params_ = param_seq.finish();
  if (failed) {
    return;
  }
  // Bind parameters (patterns may destructure) after allocas exist.
  // They are locals from here on, so they are the function's own scope
  // and a return ends them along with everything declared inside.
  // One report per function: the budget is per function, and every
  // frame past it would otherwise repeat the same diagnostic.
  reported_too_deep_ = false;
  binding_param_ = true;
  const std::span<const ast::ItemFnParam> params = fn.params;
  const usize variadic_at = variadic ? params.size() - 1 : params.size();
  // Map each pending runtime register to its entry parameter, skipping
  // comp parameters which ride the specialization.
  std::vector<usize> runtime_param_idx;
  usize idx_at = 0;
  for (usize e = 0; e < entry.params.size(); ++e) {
    if (idx_at < comp.size() && comp[idx_at] == e) {
      ++idx_at;
      continue;
    }
    runtime_param_idx.push_back(e);
  }
  usize pending_at = 0;
  comp_at = 0;
  usize comp_arg_at = 0;
  for (usize i = 0; i < params.size() && !failed; ++i) {
    if (variadic && i == variadic_at) {
      // Trailing runtime parameters are the collected variadic slots;
      // an `args[i]` selection reads the i-th one from this list.
      CompVal shape;
      shape.value.tag = CompValue::Tag::Variadic;
      for (; pending_at < runtime_param_idx.size(); ++pending_at) {
        const ir::TypeIdx ptype = entry.params[runtime_param_idx[pending_at]];
        const ir::RegisterIdx preg = pending_params_[pending_at];
        // A collected argument owns its value. Give it a local place the
        // drop pass can end, like every other parameter, instead of
        // leaving the register as an unowned slot that leaks whatever
        // the caller moved in.
        const ir::RegisterIdx addr =
            emit(ir::Opcode::Alloca, ptype, {size_one});
        emit_void(ir::Opcode::Store,
                  {to_operand(preg, ptype), to_operand(addr, ptype)});
        const u32 slot = static_cast<u32>(locals.size());
        locals.emplace_back("", addr, ptype);
        locals[slot].is_param = true;
        record_event(OwnershipEvent::Kind::Bind, slot, {}, fn.name.span);
        addr_names_.push_back({addr, "", /*is_param=*/true});
        variadic_slots_.push_back(
            Val{to_operand(addr, ptype), ptype, true, true});
        shape.value.slot_types.push_back(ptype);
      }
      CompScope scope;
      scope.frames.emplace_back();
      if (!comp_lowering_.bind_pattern(mod, params[i].pattern, shape, scope,
                                       fn.name.span)) {
        return;
      }
      for (auto& binding : scope.frames.back()) {
        comp_scope_.push_back(std::move(binding));
      }
      break;
    }
    const ir::TypeIdx ptype = entry.params[i];
    if (comp_at < comp.size() && comp[comp_at] == i) {
      ++comp_at;
      // Comp parameters bind their specialized constants for nested
      // comp evaluation. Like comp declarations they take no runtime
      // addresses; runtime reads splice through comp_scope_.
      const CompVal& arg = entry.comp_args[comp_arg_at++];
      CompScope scope;
      scope.frames.emplace_back();
      if (!comp_lowering_.bind_pattern(mod, params[i].pattern, arg, scope,
                                       fn.name.span)) {
        return;
      }
      for (auto& binding : scope.frames.back()) {
        comp_scope_.push_back(std::move(binding));
      }
      continue;
    }
    const ir::RegisterIdx preg = pending_params_[pending_at++];
    Val param{to_operand(preg, ptype), ptype, false, true};
    const usize params_at = locals.size();
    // Parameters live in memory like locals so borrows observe them.
    if (tag_of(ptype) == ir::TypeTag::Void) {
      bind_pattern(params[i].pattern, param);
    } else {
      const ir::RegisterIdx addr = emit(ir::Opcode::Alloca, ptype, {size_one});
      emit_void(ir::Opcode::Store,
                {to_operand(preg, ptype), to_operand(addr, ptype)});
      bind_pattern(params[i].pattern,
                   Val{to_operand(addr, ptype), ptype, true, true});
    }
    // The caller owns what arrived here, so these slots outlive the
    // return that ends the frame.
    for (usize slot = params_at; slot < locals.size(); ++slot) {
      locals[slot].is_param = true;
      param_of_local_[static_cast<u32>(slot)] = static_cast<u32>(i);
    }
  }
  pending_params_.clear();
  binding_param_ = false;
  if (is_destructor(entry.item) && !locals.empty()) {
    // The receiver ends from this body: the walk would run the
    // destructor this body is, and a value it has partly ended has no
    // spelling.
    end_exempt_ = 0;
  }
  if (failed) {
    return;
  }
  // The function's own scope exit ends everything the body's block
  // declares, so the block's scope exit would place the same ends twice
  // at the same position.
  Val body = lower_block(fn.body, nullptr, /*scope_record=*/false);
  if (failed) {
    return;
  }
  if (terminated_cur()) {
    return;
  }
  const ir::TypeTag body_tag = tag_of(body.type);
  if (body_tag == ir::TypeTag::Never) {
    emit_void(ir::Opcode::Unreachable, {});
    return;
  }
  // Falling off the end ends the parameters too. The result is taken
  // first, which moves it out of the value it came from, so the scope
  // exit does not end it again.
  if (body_tag == ir::TypeTag::Void) {
    record_end(0, fn.name.span);
    emit_void(ir::Opcode::Ret, {});
    return;
  }
  const ir::OperandIdx result = use_value(body);
  record_end(0, fn.name.span);
  emit_void(ir::Opcode::Ret, {result});
}

void Lowerer::lower_closure_fn(const FnEntry& entry) {
  const u32 mod = entry.mod;
  module = mod;
  cur_inst_ = entry.inst;
  begin_body();
  body_fn_ = entry.idx;

  const analyzer::CheckedModule::ClosureLit* lit = closure_lit(entry.closure);
  const analyzer::CheckedModule::ClosureFn* fn = nullptr;
  if (lit == nullptr) {
    fn = pkg.modules[mod].closure_fn_of(entry.closure, entry.inst);
  }
  if (lit == nullptr && fn == nullptr) {
    internal(ast.exprs[entry.closure].span, "closure without checking");
    return;
  }
  switch_to(reserve_block());
  cur_span_ = ast.exprs[entry.closure].span;
  body_def_span_ = ast.exprs[entry.closure].span;
  const u64 closure_key =
      (static_cast<u64>(entry.closure.idx) << 32) | entry.inst;
  const auto depth_found = closure_body_depth_.find(closure_key);
  frame_depth_ =
      depth_found == closure_body_depth_.end() ? 0 : depth_found->second;
  const auto outer_found = closure_capture_outer_.find(closure_key);
  const std::vector<u32>* outer_captures =
      outer_found == closure_capture_outer_.end() ? nullptr
                                                  : &outer_found->second;
  // Entry block parameters arrive in declaration order: the
  // environment first, then the closure's parameters. Checking
  // bound every name already, so this only wires registers.
  ir::BlockParamSeq param_seq;
  std::vector<ir::RegisterIdx> pregs;
  for (ir::TypeIdx ptype : entry.params) {
    const ir::RegisterIdx reg = claim_reg();
    builder.reg(
        {.type = ptype, .def_idx = ir::InstructionIdx(base::INVALID_IDX)});
    param_seq.push(builder.block_param({.type = ptype, .reg = reg}));
    pregs.push_back(reg);
  }
  pending_block_params_ = param_seq.finish();
  if (failed) {
    return;
  }
  reported_too_deep_ = false;
  binding_param_ = true;
  if (lit != nullptr && !lit->captures.empty()) {
    // Captures come from the environment the creation site built.
    // They bind first so a parameter of the same name shadows one,
    // the way checking resolved it. A moved Copy value lives in the
    // slot itself; a reference is loaded out of it and is the place
    // the capture names.
    const ir::TypeIdx env_ty = closure_env_type(lit->captures);
    for (usize i = 0; i < lit->captures.size() && !failed; ++i) {
      const analyzer::CheckedModule::ClosureLit::Capture& capture =
          lit->captures[i];
      const ir::TypeIdx field_ty =
          capture.mode == ast::CaptureMode::Move
              ? capture.type
              : builder.reference_type(capture.type,
                                       capture.mode == ast::CaptureMode::Mut);
      const ir::RegisterIdx field =
          emit(ir::Opcode::GetElementPtr, field_ty,
               {to_operand(pregs[0], env_ty), zero_i32, index_operand(i)});
      if (capture.mode == ast::CaptureMode::Move) {
        locals.emplace_back(capture.name, field, capture.type);
        // The environment owns this field, and the closure may run
        // again: moving it out is moving out of borrowed content, which
        // is what the borrow pass refuses.
        addr_names_.push_back({field, capture.name, false, true});
        continue;
      }
      const ir::RegisterIdx ref =
          emit(ir::Opcode::Load, field_ty, {to_operand(field, field_ty)});
      locals.emplace_back(capture.name, ref, capture.type);
      // A reference capture names an outer place, so its extent is that
      // place's, whatever position the capture list gave it.
      if (outer_captures != nullptr && i < outer_captures->size()) {
        locals.back().outer_index = (*outer_captures)[i];
      }
      addr_names_.push_back({ref, capture.name, false, true});
    }
  }
  if (lit != nullptr) {
    for (usize i = 0; i < lit->params.size() && !failed; ++i) {
      // The entry block holds every parameter, wildcards included, so
      // the slot is where the value arrives, not the index in `params`.
      const usize slot = lit->params[i].slot + 1;
      const ir::TypeIdx ptype = entry.params[slot];
      const std::string_view name = lit->params[i].name;
      if (tag_of(ptype) == ir::TypeTag::Void) {
        locals.emplace_back(name, ir::RegisterIdx(base::INVALID_IDX), ptype);
      } else {
        const ir::RegisterIdx addr =
            emit(ir::Opcode::Alloca, ptype, {size_one});
        emit_void(ir::Opcode::Store,
                  {to_operand(pregs[slot], ptype), to_operand(addr, ptype)});
        locals.emplace_back(name, addr, ptype);
        record_event(OwnershipEvent::Kind::Bind,
                     static_cast<u32>(locals.size() - 1), {}, cur_span_);
        addr_names_.push_back({addr, name, binding_param_});
        record_debug_var(addr, name, ptype, cur_span_, /*is_param=*/true);
      }
      // The caller owns what arrived here, so these slots outlive the
      // return that ends the frame.
      locals.back().is_param = true;
    }
  }
  binding_param_ = false;
  if (failed) {
    return;
  }
  if (lit != nullptr) {
    const ast::ExprNode& body = ast.exprs[lit->body];
    Val lowered =
        body.kind == ast::ExprKind::Block
            ? lower_block(body.payload.get<ast::ExprBlock>().block, nullptr)
            : lower_expr(lit->body, nullptr);
    if (failed) {
      return;
    }
    if (terminated_cur()) {
      return;
    }
    const ir::TypeTag body_tag = tag_of(lowered.type);
    if (body_tag == ir::TypeTag::Never) {
      emit_void(ir::Opcode::Unreachable, {});
      return;
    }
    if (body_tag == ir::TypeTag::Void) {
      record_end(0, cur_span_);
      emit_void(ir::Opcode::Ret, {});
      return;
    }
    const ir::OperandIdx result = use_value(lowered);
    record_end(0, cur_span_);
    emit_void(ir::Opcode::Ret, {result});
    return;
  }
  // A coerced plain function: forward the parameters, dropping the
  // environment the closure value carries.
  const analyzer::CheckedModule& def = pkg.modules[fn->module];
  const analyzer::CheckedModule::FnSig& sig = def.functions[fn->index];
  const ir::FunctionIdx target =
      fn_index(fn->module, sig.item, sig.name, sig.params, sig.ret,
               analyzer::NO_INST, {}, ir::SymbolKind::Free);
  if (!target.is_valid()) {
    internal(cur_span_, "closure without function");
    return;
  }
  std::vector<ir::OperandIdx> ops;
  ops.push_back(builder.operand(ir::Operand::from_function(
      target, builder.primitive(ir::TypeTag::Function))));
  for (usize i = 1; i < entry.params.size(); ++i) {
    Val arg{to_operand(pregs[i], entry.params[i]), entry.params[i], false,
            true};
    ops.push_back(arg_for(arg, entry.params[i]));
    if (failed) {
      return;
    }
  }
  if (tag_of(sig.ret) == ir::TypeTag::Never) {
    emit_void(ir::Opcode::Call, ops);
    emit_void(ir::Opcode::Unreachable, {});
    return;
  }
  if (tag_of(sig.ret) == ir::TypeTag::Void) {
    emit_void(ir::Opcode::Call, ops);
    emit_void(ir::Opcode::Ret, {});
    return;
  }
  const ir::RegisterIdx dst = emit(ir::Opcode::Call, sig.ret, ops);
  emit_void(ir::Opcode::Ret, {to_operand(dst, sig.ret)});
}

// The synthesized `Display` body: the inline expansion for one value,
// reading the receiver through the reference the call passes and
// writing into the view it passes, exactly as the concrete expansion
// would have.
// Publishes the body a synthesized function emitted: the reserved
// blocks in reservation order, the entry block carrying the
// parameters. A specialization clones blocks of its own between
// bodies, so the reservation counter catches up with the table here.
void Lowerer::publish_body(ir::FunctionIdx fn) {
  if (fn.is_valid()) {
    if (func_spans_.size() <= fn.idx) {
      func_spans_.resize(fn.idx + 1);
    }
    func_spans_[fn.idx] = body_def_span_;
  }
  place_ends();
  if (failed) {
    return;
  }
  bool first = true;
  for (usize i = 0; i < fn_blocks_.size(); ++i) {
    const ir::BlockIdx created =
        builder.block({.instrs = streams_[i].finish(),
                       .block_params = first ? pending_block_params_
                                             : ir::BlockParamIdxRange{}});
    DCHECK(created.idx == fn_blocks_[i].idx);
    first = false;
  }
  pending_block_params_ = ir::BlockParamIdxRange{};
  builder.set_function_blocks(
      fn, ir::BlockIdxRange{fn_blocks_.front(),
                            static_cast<u32>(fn_blocks_.size())});
}

// The function that ends a value of the type: the drop pass's own walk,
// emitted once per type. A specialization's end cannot run that pass in
// place - a clone's blocks are fixed before its body is translated -
// and a call keeps one spelling of the walk.
ir::FunctionIdx Lowerer::drop_fn_for(ir::TypeIdx type) {
  const auto found = drop_fn_by_type_.find(type.idx);
  if (found != drop_fn_by_type_.end()) {
    return ir::FunctionIdx(found->second);
  }
  const ir::TypeIdx void_ty = builder.primitive(ir::TypeTag::Void);
  ir::TypeSeq params;
  params.push(storage_copy(type));
  ir::TypeSeq generics;
  generics.push(storage_copy(type));
  const std::string name =
      "drop$" + std::to_string(builder.state().functions.size());
  const ir::FunctionIdx fn =
      reserve_body_function({.return_type = void_ty,
                             .param_types = params.finish(),
                             .name = intern_name_copied(name),
                             .path = str::EMPTY_STRING_ID,
                             .kind = ir::SymbolKind::Free,
                             .generics = generics.finish()});
  drop_fn_by_type_.emplace(type.idx, fn.idx);
  builder.add_synthetic_function(fn);
  lower_drop_fn(fn, type);
  return failed ? ir::FunctionIdx::invalid() : fn;
}

void Lowerer::lower_drop_fn(ir::FunctionIdx fn, ir::TypeIdx type) {
  cur_inst_ = analyzer::NO_INST;
  begin_body();
  switch_to(reserve_block());
  cur_span_ = diag::Span{};
  const ir::RegisterIdx reg = claim_reg();
  builder.reg({.type = type, .def_idx = ir::InstructionIdx(base::INVALID_IDX)});
  ir::BlockParamSeq param_seq;
  param_seq.push(builder.block_param({.type = type, .reg = reg}));
  pending_block_params_ = param_seq.finish();
  if (failed) {
    return;
  }
  // The value arrives by value and is an owned place the body ends, so
  // the drop pass walks it the way it walks any local.
  binding_param_ = true;
  const std::string_view name = DROP_VALUE_NAME;
  const ir::RegisterIdx addr = emit(ir::Opcode::Alloca, type, {size_one});
  emit_void(ir::Opcode::Store, {to_operand(reg, type), to_operand(addr, type)});
  locals.emplace_back(name, addr, type);
  record_event(OwnershipEvent::Kind::Bind, static_cast<u32>(locals.size() - 1),
               {}, cur_span_);
  addr_names_.push_back({addr, name, /*is_param=*/true, /*is_capture=*/false});
  binding_param_ = false;
  if (failed) {
    return;
  }
  record_end(0, cur_span_);
  emit_void(ir::Opcode::Ret, {});
  publish_body(fn);
}

void Lowerer::lower_display_fn(ir::FunctionIdx fn,
                               ir::TypeIdx type,
                               ir::TypeIdx self_ty,
                               ir::TypeIdx view_ty) {
  cur_inst_ = analyzer::NO_INST;
  begin_body();
  switch_to(reserve_block());
  cur_span_ = diag::Span{};
  ir::BlockParamSeq param_seq;
  std::vector<ir::RegisterIdx> pregs;
  for (const ir::TypeIdx ptype : {self_ty, view_ty}) {
    const ir::RegisterIdx reg = claim_reg();
    builder.reg(
        {.type = ptype, .def_idx = ir::InstructionIdx(base::INVALID_IDX)});
    param_seq.push(builder.block_param({.type = ptype, .reg = reg}));
    pregs.push_back(reg);
  }
  pending_block_params_ = param_seq.finish();
  if (failed) {
    return;
  }
  ir::RegisterIdx total = ir::RegisterIdx::invalid();
  if (!fmt_lowering_.emit_scalar_display(cur_span_, type, pregs[0], pregs[1],
                                         view_ty, total)) {
    return;
  }
  emit_void(ir::Opcode::Ret, {to_operand(total, usize_type())});
  publish_body(fn);
}

// The inline expansion for one formattable value, emitted as a
// function's whole body: the value arrives through the receiver's
// reference and the destination view, and the total an unbounded
// destination would take is the answer.
bool Lowerer::Fmt::emit_scalar_display(diag::Span span,
                                       ir::TypeIdx type,
                                       ir::RegisterIdx value_ref,
                                       ir::RegisterIdx view,
                                       ir::TypeIdx view_ty,
                                       ir::RegisterIdx& total) {
  const ir::TypeIdx usize_ty = owner_.usize_type();
  // The expansion reads its argument from an address; the slot gives
  // the value behind the receiver's reference one.
  ir::TypeSeq seq;
  seq.push(owner_.storage_copy(type));
  const ir::TypeIdx tuple_ty = owner_.builder.tuple_type(seq.finish());
  const ir::RegisterIdx slot =
      owner_.emit(ir::Opcode::Alloca, tuple_ty, {owner_.size_one});
  const ir::RegisterIdx field =
      owner_.emit(ir::Opcode::GetElementPtr, type,
                  {owner_.to_operand(slot, tuple_ty), owner_.zero_i32,
                   owner_.index_operand(0)});
  const ir::RegisterIdx value =
      owner_.emit(ir::Opcode::Load, type, {owner_.to_operand(value_ref, type)});
  owner_.emit_void(ir::Opcode::Store, {owner_.to_operand(value, type),
                                       owner_.to_operand(field, type)});
  ir::OperandIdx bytes = ir::OperandIdx::invalid();
  ir::OperandIdx len = ir::OperandIdx::invalid();
  const Val receiver{owner_.to_operand(view, view_ty), view_ty, false, false};
  if (!owner_.slice_parts(receiver, bytes, len)) {
    return false;
  }
  analyzer::FmtPiece piece;
  piece.is_arg = true;
  piece.arg = 0;
  State state;
  state.capacity = len;
  state.tup_op = owner_.to_operand(slot, tuple_ty);
  state.dst_base = bytes;
  state.elem_types.push_back(type);
  if (!emit_pieces(span, {piece}, state)) {
    return false;
  }
  total = owner_.emit(ir::Opcode::Load, usize_ty,
                      {owner_.to_operand(state.tot_addr, usize_ty)});
  return !owner_.failed;
}

void Lowerer::run() {
  block_next_ = static_cast<u32>(builder.state().blocks.size());
  // The staged modules' files name the library's declarations: a
  // synthesized instantiation carries its declaration's span, so the
  // file is what tells a library item from the program's.
  for (const analyzer::ModuleNode* node : pkg.tree.modules) {
    if ((!node->is_staged && !node->is_prelude) ||
        node->file == source::UNKNOWN_FILE) {
      continue;
    }
    staged_files_.insert(static_cast<u32>(node->file));
    for (ast::ItemIdx item : node->items) {
      const source::FileId file = ast.items[item].span.file;
      if (file != source::UNKNOWN_FILE) {
        staged_files_.insert(static_cast<u32>(file));
      }
    }
  }
  // Seed one-time operands before any function body runs.
  {
    const ir::TypeIdx i32 = builder.primitive(ir::TypeTag::I32);
    ir::Immutable one{.type = i32, .data = {}};
    one.data.i32_value = 1;
    size_one = to_operand(builder.immutable(one), i32);
    ir::Immutable zero{.type = i32, .data = {}};
    zero.data.i32_value = 0;
    zero_i32 = to_operand(builder.immutable(zero), i32);
  }
  // Comp fn bodies first: the IR engine needs them materialized before
  // any ordinary body can ask the evaluator for a value. Only the ones
  // with no `comp` parameters are seeded here; a specialization is
  // reserved on demand like any other instantiation.
  for (u32 m = 0; m < static_cast<u32>(pkg.modules.size()); ++m) {
    // A summary's module carries signatures and no bodies; the
    // package's own artifact holds the code.
    if (pkg.tree.modules[m]->is_summary) {
      continue;
    }
    const analyzer::CheckedModule& checked = pkg.modules[m];
    for (const auto& sig : checked.functions) {
      // A variadic comp fn exists only for compile-time shape access;
      // its body has no runtime form and cannot be called at runtime.
      if (!sig.item.is_valid() || !sig.is_comp ||
          !comp_positions(sig.item).empty() ||
          ast.items[sig.item].kind == ast::ItemKind::Intrinsic ||
          sig.is_extern) {
        continue;
      }
      const ast::ItemFn& decl = ast.items[sig.item].payload.get<ast::ItemFn>();
      if (!decl.params.empty() && decl.params.back().is_variadic) {
        continue;
      }
      if (ast.items[sig.item].kind == ast::ItemKind::Fn &&
          !ast.items[sig.item].payload.get<ast::ItemFn>().generic.empty()) {
        continue;
      }
      fn_index(m, sig.item, sig.name, sig.params, sig.ret, analyzer::NO_INST,
               {});
      if (failed) {
        return;
      }
    }
  }
  // The work list's comp prefix, counted by what is on it: a merged
  // summary's bodies hold entries in `fns` and never lower here
  const usize comp_prefix = worklist_.size();
  // Seed every checked non-comp signature so bodies without call
  // sites still reach codegen. A generic impl contributes one
  // signature per instantiation, keyed by its self type.
  for (u32 m = 0; m < static_cast<u32>(pkg.modules.size()); ++m) {
    // A summary's module carries signatures and no bodies; the
    // package's own artifact holds the code.
    if (pkg.tree.modules[m]->is_summary) {
      continue;
    }
    // The staged toolchain's functions register when lowered code
    // names them: a call or a function value goes through fn_index,
    // which reserves the row and enqueues the body. The toolchain's
    // own bodies are the ones a small program would otherwise lower,
    // borrow, and encode without ever running; the package's own
    // modules lower whole so their diagnostics stay complete. A member
    // of the toolchain the run itself checks or builds is the run's
    // own subject - its files stage in place of the embedded copies,
    // and the bodies this run answers for are the ones the staged skip
    // would hide - so it lowers whole the way an unstaged package's
    // modules do.
    const bool staged = pkg.tree.modules[m]->is_staged && !lowers_whole(m);
    const analyzer::CheckedModule& checked = pkg.modules[m];
    for (const auto& method : checked.methods) {
      if (staged) {
        continue;
      }
      if (!method.item.is_valid() || !comp_positions(method.item).empty() ||
          ast.items[method.item].kind == ast::ItemKind::Intrinsic) {
        continue;
      }
      // The definition-site check's rows never lower: the
      // specialization pass is what consumes them. The key says so even
      // when the signature is concrete - a method called on a concrete
      // receiver inside a generic body carries one.
      if (method.method_inst == analyzer::PARAM_INST ||
          signature_names_param(builder.state(), method.params, method.ret,
                                method.self_type, param_memo_) ||
          parametric_body_items_.contains(method.item.idx)) {
        continue;
      }
      // A method with its own type parameters is reserved at its call
      // site, which spells them.
      if (!ast.items[method.item].payload.get<ast::ItemFn>().generic.empty()) {
        continue;
      }
      const u32 inst = method.method_inst != analyzer::NO_INST
                           ? method.method_inst
                           : generic_inst_index(method.self_type);
      // The kind comes from the receiver, not from which call site
      // reserved the body first, so a symbol does not depend on
      // lowering order.
      const ir::SymbolKind kind =
          method.receiver == analyzer::CheckedModule::ReceiverKind::None
              ? ir::SymbolKind::Assoc
              : ir::SymbolKind::Method;
      fn_index(m, method.item, method.name, method.params, method.ret, inst, {},
               kind, {}, method.self_type);
      if (failed) {
        return;
      }
    }
    for (const auto& sig : checked.functions) {
      if (!sig.item.is_valid() || !comp_positions(sig.item).empty() ||
          ast.items[sig.item].kind == ast::ItemKind::Intrinsic ||
          sig.is_extern) {
        continue;
      }
      // A method's row among the functions is the signature the call table
      // needs; the loop above seeded the body. Walking the module's methods
      // to tell the two apart charged a module for its methods once per
      // function it held.
      if (sig.is_method) {
        continue;
      }
      // Generic free functions reserve per instantiation on first
      // call, like comp specializations; seeding them here would
      // lower one body under the wrong instantiation key, and the
      // definition-site check's rows never lower at all.
      if (sig.inst == analyzer::PARAM_INST ||
          (ast.items[sig.item].kind == ast::ItemKind::Fn &&
           !ast.items[sig.item].payload.get<ast::ItemFn>().generic.empty())) {
        continue;
      }
      const ast::ItemFn& decl = ast.items[sig.item].payload.get<ast::ItemFn>();
      if (!decl.params.empty() && decl.params.back().is_variadic) {
        continue;
      }
      // A generated test driver joins a project member's tree as a staged
      // module, so its `main` is the one staged body nothing in lowered
      // code names before the emitter looks for an entry. Seed that one
      // entry candidate; the worklist reaches the rest from it.
      if (staged && (sig.name != "main" || !decl.params.empty())) {
        continue;
      }
      fn_index(m, sig.item, sig.name, sig.params, sig.ret, analyzer::NO_INST,
               {});
      if (failed) {
        return;
      }
    }
  }
  // Every signature is seeded, so the body phase's operand, instruction
  // and register counts are known to within a small constant per
  // function. Sizing the storage once here keeps the tables from
  // doubling a dozen times over the run: a discarded doubling costs as
  // much as the block that replaces it.
  {
    // Per function, measured on the corpora tools/perf_compiler.py generates: a
    // plain body lowers to about this many operands, instructions and
    // registers, and to one span per instruction once the drop pass has
    // added its glue.
    constexpr usize OPERANDS_PER_FUNCTION = 90;
    constexpr usize INSTRUCTIONS_PER_FUNCTION = 61;
    constexpr usize REGISTERS_PER_FUNCTION = 23;
    const usize fn_count = fns.size();
    builder.reserve_operands(fn_count * OPERANDS_PER_FUNCTION);
    builder.reserve_instrs(fn_count * INSTRUCTIONS_PER_FUNCTION);
    builder.reserve_registers(fn_count * REGISTERS_PER_FUNCTION);
    instr_spans_.reserve(fn_count * INSTRUCTIONS_PER_FUNCTION);
    instr_traces_.reserve(fn_count * INSTRUCTIONS_PER_FUNCTION);
  }
  // The definition-site check's bodies: one function per generic item,
  // emitted once with the `Param` nodes its signature resolved
  //. The list is what the specialization clones and what
  // the borrow pass and the backends skip.
  for (const analyzer::ParametricBody& body : pkg.parametric_bodies) {
    if (body.module >= pkg.tree.modules.size() ||
        pkg.tree.modules[body.module]->is_summary ||
        body.item.idx >= ast.items.size()) {
      continue;
    }
    const ast::ItemNode& node = ast.items[body.item];
    if (node.kind != ast::ItemKind::Fn) {
      continue;
    }
    const std::string_view name = node.payload.get<ast::ItemFn>().name.name;
    const ir::SymbolKind kind =
        !body.self_type.is_valid()
            ? ir::SymbolKind::Free
            : (body.receiver == analyzer::CheckedModule::ReceiverKind::None
                   ? ir::SymbolKind::Assoc
                   : ir::SymbolKind::Method);
    std::vector<ir::TypeIdx> parameters;
    parameters.reserve(body.param_count);
    for (u32 i = 0; i < body.param_count; ++i) {
      parameters.push_back(builder.param_type(i));
    }
    const ir::FunctionIdx fn =
        fn_index(body.module, body.item, name, body.params, body.ret,
                 analyzer::PARAM_INST, {}, kind, parameters, body.self_type,
                 /*parametric=*/true);
    if (failed || !fn.is_valid()) {
      return;
    }
    builder.add_parametric_function(fn);
  }
  // Lower bodies, then publish functions in reservation order so
  // the pre-assigned indexes line up with storage positions.
  // The publish step reads the entry the work list named, so a done item is the
  // index of that entry rather than a copy of it: lowering a body can add
  // entries, which is why the body works on a copy of its own, but the entry it
  // lowered is the one that gets published.
  struct Done {
    u32 fn;
    ir::BlockIdxRange blocks;
  };
  const auto lower_and_publish =
      [&](const FnEntry& entry) -> ir::BlockIdxRange {
    // The function name is interned storage: profiling by PrintableName
    // would allocate, so the trace names what the Lowerer names - the
    // source spelling, which collides only when overloads do, and
    // overloads are an instantiation key apart.
    {
      PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(profiler, entry.name,
                                               "lower-fn");
      lower_fn(entry);
    }
    if (entry.idx.is_valid()) {
      if (func_spans_.size() <= entry.idx.idx) {
        func_spans_.resize(entry.idx.idx + 1);
      }
      func_spans_[entry.idx.idx] = body_def_span_;
    }
    if (failed) {
      return ir::BlockIdxRange{};
    }
    // The ends of the body's places are the pass's to place; it rewrites
    // the streams before the blocks are published.
    place_ends();
    if (failed) {
      return ir::BlockIdxRange{};
    }
    // Publish reserved blocks in reservation order; entry block
    // carries the recorded parameters. Reservation order is creation
    // order, so the blocks a body published are one run and its index
    // and count name them without a list.
    bool first = true;
    for (usize i = 0; i < fn_blocks_.size(); ++i) {
      ir::BlockIdx created =
          builder.block({.instrs = streams_[i].finish(),
                         .block_params = first ? pending_block_params_
                                               : ir::BlockParamIdxRange{}});
      DCHECK(created.idx == fn_blocks_[i].idx);
      DCHECK(created.idx == fn_blocks_.front().idx + i);
      first = false;
    }
    pending_block_params_ = ir::BlockParamIdxRange{};
    if (fn_blocks_.empty()) {
      return ir::BlockIdxRange{};
    }
    return ir::BlockIdxRange{fn_blocks_.front(),
                             static_cast<u32>(fn_blocks_.size())};
  };
  // The comp prefix is lowered and materialized before the rest; its
  // names are interned first so the function records can take them.
  std::vector<Done> prefix_done;
  prefix_done.reserve(comp_prefix);
  for (usize w = 0; w < comp_prefix && !failed; ++w) {
    const u32 fn = worklist_[w];
    const FnEntry entry = fns[fn];
    prefix_done.push_back({fn, lower_and_publish(entry)});
  }
  if (failed) {
    return;
  }
  if (!resolve_names()) {
    return;
  }
  for (const Done& lowered : prefix_done) {
    materialize(fns[lowered.fn], lowered.blocks);
  }
  std::vector<Done> done;
  DCHECK(worklist_.size() >= comp_prefix);
  done.reserve(worklist_.size() - comp_prefix);
  for (usize w = comp_prefix; w < worklist_.size() && !failed; ++w) {
    const u32 fn = worklist_[w];
    const FnEntry entry = fns[fn];
    done.push_back({fn, lower_and_publish(entry)});
  }
  if (failed) {
    return;
  }
  if (!resolve_names()) {
    return;
  }
  for (const Done& lowered : done) {
    materialize(fns[lowered.fn], lowered.blocks);
  }
  // Specialization: resolve the callee records concrete
  // bodies carry, lower the bodies a dispatch resolution enqueues, and
  // resolve theirs in turn. Clones are resolved as they are built, so
  // the sweep only has to pick up newly lowered bodies.
  usize lowered_upto = worklist_.size();
  while (!failed) {
    specialize();
    if (failed) {
      return;
    }
    if (worklist_.size() == lowered_upto) {
      break;
    }
    std::vector<Done> extra;
    for (usize w = lowered_upto; w < worklist_.size() && !failed; ++w) {
      const u32 fn = worklist_[w];
      const FnEntry entry = fns[fn];
      extra.push_back({fn, lower_and_publish(entry)});
    }
    if (failed) {
      return;
    }
    if (!resolve_names()) {
      return;
    }
    for (const Done& lowered : extra) {
      materialize(fns[lowered.fn], lowered.blocks);
    }
    lowered_upto = worklist_.size();
  }
  if (!failed) {
    // Every body has been lowered, so the kept-parameter summaries are
    // complete and the deferred call-site checks can run.
    finish_kept_checks();
  }
}

bool Lowerer::resolve_names() {
  // The names the work list recorded are interned in one gather, in the
  // order the entries were made rather than the order the bodies ran, and
  // each entry takes the handle it was given. A later gather re-interns
  // the earlier names to the same handles and picks up the new ones.
  strings.gather(name_bins_);
  bool names_ok = true;
  for (const ir::SymbolTable::Bins& producer : name_bins_) {
    for (const std::vector<ir::SymbolTable::Pending>& shard : producer.shards) {
      for (const ir::SymbolTable::Pending& pending : shard) {
        fns[pending.key].name_id = pending.handle;
        builder.set_function_name(ir::FunctionIdx(pending.key), pending.handle);
        names_ok = names_ok && pending.handle != str::INVALID_STRING_POOL_ID;
      }
    }
  }
  if (!names_ok) {
    (void)report_name_table_exhausted();
    return false;
  }
  return true;
}

void Lowerer::materialize(const FnEntry& entry, ir::BlockIdxRange blocks) {
  // Every staged module is toolchain sources, facades and siblings
  // alike; only facades are preludes. A parametric body counts
  // through the storage's parametric list instead, because no source
  // function stands for one.
  if (pkg.tree.modules[entry.mod]->is_staged && !entry.parametric) {
    ++prelude_functions_;
  }
  builder.set_function_blocks(entry.idx, blocks);
}

// A function's streams are handed to the drop pass after its body is lowered,
// and the pass rewrites them by copying the instructions it read into a fresh
// range. The instructions it read stay in the table with no block
// referring to them: they carry spans, they define the registers the copies
// define, and a register's definition still points at one of them. Dropping
// them leaves one instruction per index a block owns, so a definition, a span,
// and a pass reading the table all name the same instruction.
void Lowerer::compact_instrs() {
  ir::StorageState state = std::move(builder).take_state();
  const usize count = state.instrs.size();
  std::vector<u8> owned(count, 0);
  usize kept = 0;
  for (usize b = 0; b < state.blocks.size(); ++b) {
    for (ir::InstructionIdx idx : state.blocks[ir::BlockIdx(b)].instrs) {
      if (!owned[idx.idx]) {
        owned[idx.idx] = true;
        ++kept;
      }
    }
  }
  if (kept == count) {
    builder = ir::StorageBuilder(std::move(state));
    return;
  }
  DCHECK_EQ(instr_spans_.size(), count);
  // The table compacts in place: kept entries slide towards the front, and a
  // destination is never above a source the walk has already read.
  std::vector<u32> moved(count, 0);
  ir::Instruction* const instrs = state.instrs.data();
  u32 next = 0;
  for (usize i = 0; i < count; ++i) {
    if (!owned[i]) {
      continue;
    }
    const u32 to = next++;
    moved[i] = to;
    instrs[to] = instrs[i];
    instr_spans_[to] = instr_spans_[i];
    instr_traces_[to] = instr_traces_[i];
  }
  // Instruction is not default constructible, and the early return above leaves
  // a table with an entry to fill from: this only ever shrinks.
  DCHECK_GT(count, 0);
  state.instrs.resize(kept, instrs[0]);
  instr_spans_.resize(kept);
  instr_traces_.resize(kept);
  for (usize b = 0; b < state.blocks.size(); ++b) {
    ir::InstructionIdxRange& range = state.blocks[ir::BlockIdx(b)].instrs;
    if (range.empty()) {
      continue;
    }
    DCHECK(owned[range.head().idx]);
    range = ir::InstructionIdxRange(ir::InstructionIdx(moved[range.head().idx]),
                                    range.size());
  }
  for (usize r = 0; r < state.registers.size(); ++r) {
    ir::Register& reg = state.registers[ir::RegisterIdx(r)];
    if (!reg.def_idx.is_valid()) {
      continue;
    }
    reg.def_idx = owned[reg.def_idx.idx]
                      ? ir::InstructionIdx(moved[reg.def_idx.idx])
                      : ir::InstructionIdx::invalid();
  }
  builder = ir::StorageBuilder(std::move(state));
}

base::Result<ir::VerifiedStorage, ir::VerificationError> Lowerer::finish(
    ir::StorageState* failed_out) && {
  return std::move(builder).build(failed_out);
}
namespace {

// Whether a module belongs to the package being built rather than to
// something staged beside it: the staged std members sit at the tail of
// the module list, and a path dependency's modules carry its root.
bool is_own_module(const analyzer::ModuleTree& tree, u32 mod) {
  const usize own = tree.modules.size();
  if (mod >= own || own - tree.staged_modules <= mod) {
    return false;
  }
  return tree.module_roots.empty() ||
         tree.module_roots[mod] == analyzer::NO_PACKAGE_ROOT;
}

// Whether a method's first parameter is its receiver, which the grammar
// writes `self`.
bool takes_receiver(const ast::AstArena& ast, const ast::ItemFn& fn) {
  if (fn.params.empty()) {
    return false;
  }
  const ast::PatternNode& pattern = ast.patterns[fn.params.front().pattern];
  if (pattern.kind == ast::PatternKind::Ident) {
    return pattern.payload.ident.name.name == "self";
  }
  if (pattern.kind == ast::PatternKind::MutIdent) {
    return pattern.payload.mut_ident.name.name == "self";
  }
  return false;
}

// The package's public surface for the summary: one row per
// public item of the package's own modules. A concrete item names the
// lowered code that carries it; a generic one knows only its
// declaration, because instantiating it needs the body, so the row says
// the dependent must not try.
// What a function's symbol kind spells in a summary row.
ir::SummaryKind summary_kind_of(ir::SymbolKind kind) {
  switch (kind) {
    case ir::SymbolKind::Assoc: return ir::SummaryKind::Assoc;
    case ir::SymbolKind::Method: return ir::SummaryKind::Method;
    default: return ir::SummaryKind::Free;
  }
}

// A module's declaration tables, looked up by the item that declared the
// row. A short table is scanned; past that it is indexed once here, keeping
// the first row per item - the row a scan returns.
constexpr usize DECL_INDEX_MIN = 64;

struct ModuleDecls {
  std::unordered_map<u32, ir::TypeIdx> structs;
  std::unordered_map<u32, ir::TypeIdx> enums;
  std::unordered_map<u32, ir::TypeIdx> methods;
};

template <typename Rows, typename Pick>
std::unordered_map<u32, ir::TypeIdx> index_by_item(const Rows& rows,
                                                   Pick pick) {
  std::unordered_map<u32, ir::TypeIdx> index;
  index.reserve(rows.size());
  for (const auto& row : rows) {
    index.emplace(row.item.idx, row.*pick);
  }
  return index;
}

ir::TypeIdx indexed_type(const std::unordered_map<u32, ir::TypeIdx>& index,
                         ast::ItemIdx item) {
  const auto found = index.find(item.idx);
  return found == index.end() ? ir::TypeIdx(base::INVALID_IDX) : found->second;
}

// The nominal an associated function or method belongs to, found by the
// item the checked method tables recorded for it. A generic impl's
// declaration-shaped owner is the one whose type names a parameter; a
// concrete instantiation is the fallback.
ir::TypeIdx method_owner_of(const analyzer::CheckedPackage& pkg,
                            const std::vector<ModuleDecls>& decls,
                            u32 mod,
                            ast::ItemIdx item,
                            const ir::StorageState& state) {
  if (mod >= pkg.modules.size()) {
    return ir::TypeIdx(base::INVALID_IDX);
  }
  if (mod < decls.size() && !decls[mod].methods.empty()) {
    return indexed_type(decls[mod].methods, item);
  }
  ir::TypeIdx found = ir::TypeIdx(base::INVALID_IDX);
  for (const analyzer::CheckedModule::MethodInfo& info :
       pkg.modules[mod].methods) {
    if (info.item != item || !info.self_type.is_valid()) {
      continue;
    }
    if (ir::type_names_param(state, info.self_type)) {
      return info.self_type;
    }
    if (!found.is_valid()) {
      found = info.self_type;
    }
  }
  return found;
}

// The nominal a declaration interned, found by the item the checked
// tables recorded for it; the definition's row precedes any
// instantiation's.
ir::TypeIdx nominal_type_of(const analyzer::CheckedPackage& pkg,
                            const std::vector<ModuleDecls>& decls,
                            u32 mod,
                            ast::ItemIdx item,
                            bool is_struct) {
  if (mod >= pkg.modules.size()) {
    return ir::TypeIdx(base::INVALID_IDX);
  }
  const ModuleDecls* index = mod < decls.size() ? &decls[mod] : nullptr;
  if (is_struct) {
    if (index != nullptr && !index->structs.empty()) {
      return indexed_type(index->structs, item);
    }
    for (const analyzer::CheckedModule::StructInfo& info :
         pkg.modules[mod].structs) {
      if (info.item == item) {
        return info.type;
      }
    }
    return ir::TypeIdx(base::INVALID_IDX);
  }
  if (index != nullptr && !index->enums.empty()) {
    return indexed_type(index->enums, item);
  }
  for (const analyzer::CheckedModule::EnumInfo& info : pkg.modules[mod].enums) {
    if (info.item == item) {
      return info.type;
    }
  }
  return ir::TypeIdx(base::INVALID_IDX);
}

// The declaration-shaped type a generic nominal's row names: the
// instance the parametric bodies were built with, whose arguments are
// the item's own parameters, in order.
ir::TypeIdx generic_declaration_type(const ir::StorageState& state,
                                     bool is_struct,
                                     str::StringPoolId name) {
  const auto declared = [&](ir::TypeIdxRange params) {
    if (params.size() == 0) {
      return false;
    }
    for (u32 i = 0; i < params.size(); ++i) {
      const ir::TypeIdx param(params.head().idx + i);
      if (state.types[param].tag != ir::TypeTag::Param ||
          state.types[param].as_param().value != i) {
        return false;
      }
    }
    return true;
  };
  for (u32 i = 0; i < static_cast<u32>(state.types.size()); ++i) {
    const ir::TypeNode& node = state.types[ir::TypeIdx(i)];
    if (is_struct) {
      if (node.tag != ir::TypeTag::Struct) {
        continue;
      }
      const ir::StructType& shape = state.struct_types[node.as_struct()];
      if (shape.name == name && declared(shape.params)) {
        return ir::TypeIdx(i);
      }
      continue;
    }
    if (node.tag != ir::TypeTag::Enum) {
      continue;
    }
    const ir::EnumType& shape = state.enum_types[node.as_enum()];
    if (shape.name == name && declared(shape.params)) {
      return ir::TypeIdx(i);
    }
  }
  return ir::TypeIdx(base::INVALID_IDX);
}

// The owner an impl's method rows name, read from the impl's target:
// the declaration-shaped instance for a generic impl, the interned one
// for a concrete impl.
ir::TypeIdx impl_owner_of(const analyzer::CheckedPackage& pkg,
                          const std::vector<ModuleDecls>& decls,
                          const ast::AstArena& ast,
                          const ir::StorageState& state,
                          ir::SymbolTable& strings,
                          u32 mod,
                          ast::ItemIdx impl_item) {
  if (mod >= pkg.modules.size() || !impl_item.is_valid()) {
    return ir::TypeIdx(base::INVALID_IDX);
  }
  const ast::ItemImpl& impl = ast.items[impl_item].payload.get<ast::ItemImpl>();
  if (!impl.type.is_valid() ||
      ast.types[impl.type].kind != ast::TypeKind::Path) {
    return ir::TypeIdx(base::INVALID_IDX);
  }
  const ast::TypePath& path = ast.types[impl.type].payload.get<ast::TypePath>();
  const std::span<const ast::Ident> segments = ast.paths[path.path].segments;
  if (segments.empty()) {
    return ir::TypeIdx(base::INVALID_IDX);
  }
  const std::string_view name = segments.back().name;
  const str::StringPoolId type_name = strings.intern_name(name);
  // A generic impl's declaration-shaped instance first.
  ir::TypeIdx generic = generic_declaration_type(state, true, type_name);
  if (!generic.is_valid()) {
    generic = generic_declaration_type(state, false, type_name);
  }
  if (generic.is_valid()) {
    return generic;
  }
  // A concrete impl: the nominal item the module declares, by name.
  for (ast::ItemIdx item : pkg.tree.modules[mod]->items) {
    const ast::ItemNode& node = ast.items[item];
    const bool is_struct = node.kind == ast::ItemKind::Struct;
    if (!is_struct && node.kind != ast::ItemKind::Enum) {
      continue;
    }
    const std::string_view declared =
        is_struct ? node.payload.get<ast::ItemStruct>().name.name
                  : node.payload.get<ast::ItemEnum>().name.name;
    if (declared == name) {
      return nominal_type_of(pkg, decls, mod, item, is_struct);
    }
  }
  return ir::TypeIdx(base::INVALID_IDX);
}

std::vector<ir::SummaryEntry> collect_summary(
    const analyzer::CheckedPackage& pkg,
    const ast::AstArena& ast,
    const std::vector<Lowerer::FnEntry>& fns,
    const ir::StorageState& state,
    ir::SymbolTable& strings,
    std::vector<std::vector<ir::SummaryField>>& summary_fields) {
  // A module with many declarations would otherwise scan its tables once per
  // declaration; the table of modules stays empty until one is that large.
  std::vector<ModuleDecls> decls;
  for (u32 mod = 0; mod < pkg.modules.size(); ++mod) {
    const analyzer::CheckedModule& checked = pkg.modules[mod];
    if (checked.structs.size() <= DECL_INDEX_MIN &&
        checked.enums.size() <= DECL_INDEX_MIN &&
        checked.methods.size() <= DECL_INDEX_MIN) {
      continue;
    }
    if (decls.empty()) {
      decls.resize(pkg.modules.size());
    }
    if (checked.structs.size() > DECL_INDEX_MIN) {
      decls[mod].structs = index_by_item(
          checked.structs, &analyzer::CheckedModule::StructInfo::type);
    }
    if (checked.enums.size() > DECL_INDEX_MIN) {
      decls[mod].enums = index_by_item(
          checked.enums, &analyzer::CheckedModule::EnumInfo::type);
    }
    if (checked.methods.size() > DECL_INDEX_MIN) {
      decls[mod].methods = index_by_item(
          checked.methods, &analyzer::CheckedModule::MethodInfo::self_type);
    }
  }
  std::vector<ir::SummaryEntry> summary;
  // The parametric body a generic row carries: the definition-site body
  // a dependent's specialization clones. An item whose body
  // stays per-instantiation (`Fn`-bounded) has none.
  const auto parametric_body = [&fns](ast::ItemIdx item) -> ir::FunctionIdx {
    for (const Lowerer::FnEntry& entry : fns) {
      if (entry.parametric && entry.item == item) {
        return entry.idx;
      }
    }
    return ir::FunctionIdx(base::INVALID_IDX);
  };
  for (const Lowerer::FnEntry& entry : fns) {
    if (entry.closure.is_valid() || !entry.item.is_valid() ||
        entry.inst != analyzer::NO_INST) {
      continue;
    }
    if (!is_own_module(pkg.tree, entry.mod) || !ast.items[entry.item].is_pub) {
      continue;
    }
    if (ast.items[entry.item].kind != ast::ItemKind::Fn ||
        ast.items[entry.item].payload.get<ast::ItemFn>().is_comp) {
      // A comp call is evaluated while the package is built, so a
      // dependent cannot reach it and the row stays out.
      continue;
    }
    summary.push_back(ir::SummaryEntry{
        .function = entry.idx,
        .name = entry.name_id,
        .path = strings.intern_name(pkg.tree.modules[entry.mod]->path),
        .owner =
            entry.kind == ir::SymbolKind::Free
                ? ir::TypeIdx(base::INVALID_IDX)
                : method_owner_of(pkg, decls, entry.mod, entry.item, state),
        .kind = summary_kind_of(entry.kind)});
  }
  for (u32 mod = 0; mod < pkg.tree.modules.size(); ++mod) {
    if (!is_own_module(pkg.tree, mod)) {
      continue;
    }
    const str::StringPoolId path =
        strings.intern_name(pkg.tree.modules[mod]->path);
    for (ast::ItemIdx item : pkg.tree.modules[mod]->items) {
      const ast::ItemNode& node = ast.items[item];
      // An impl carries no visibility of its own: its methods say what
      // crosses, and a generic impl's methods have no lowered entry to
      // take a row from.
      if (!node.is_pub && node.kind != ast::ItemKind::Impl) {
        continue;
      }
      if (node.kind == ast::ItemKind::Struct ||
          node.kind == ast::ItemKind::Enum) {
        const bool is_struct = node.kind == ast::ItemKind::Struct;
        const bool generic =
            is_struct ? !node.payload.get<ast::ItemStruct>().params.empty()
                      : !node.payload.get<ast::ItemEnum>().params.empty();
        const std::string_view name =
            is_struct ? node.payload.get<ast::ItemStruct>().name.name
                      : node.payload.get<ast::ItemEnum>().name.name;
        // A generic declaration's shape exists only per instantiation;
        // the instance the parametric bodies were built with is the
        // declaration-shaped one.
        const str::StringPoolId type_name = strings.intern_name(name);
        const ir::TypeIdx type =
            generic ? generic_declaration_type(state, is_struct, type_name)
                    : nominal_type_of(pkg, decls, mod, item, is_struct);
        // A struct's field names ride with the row: without them a
        // dependent cannot spell the declaration's fields.
        std::span<const ir::SummaryField> field_names;
        if (is_struct) {
          const ast::ItemStruct& strukt = node.payload.get<ast::ItemStruct>();
          std::vector<ir::SummaryField> names;
          names.reserve(strukt.fields.size());
          for (const ast::ItemStructField& field : strukt.fields) {
            names.push_back(ir::SummaryField{
                strings.intern_name(field.name.name), field.is_pub});
          }
          summary_fields.emplace_back(std::move(names));
          field_names =
              std::span<const ir::SummaryField>(summary_fields.back());
        }
        summary.push_back(ir::SummaryEntry{
            .type = type,
            .name = strings.intern_name(name),
            .path = path,
            .fields = field_names,
            .kind = is_struct ? ir::SummaryKind::Struct : ir::SummaryKind::Enum,
            .needs_body = !type.is_valid()});
        continue;
      }
      if (node.kind == ast::ItemKind::Fn) {
        const ast::ItemFn& fn = node.payload.get<ast::ItemFn>();
        if (fn.generic.empty() || !fn.body.is_valid() || fn.is_comp) {
          continue;
        }
        const ir::FunctionIdx body = parametric_body(item);
        summary.push_back(
            ir::SummaryEntry{.function = body,
                             .name = strings.intern_name(fn.name.name),
                             .path = path,
                             .kind = ir::SummaryKind::Free,
                             .needs_body = !body.is_valid()});
        continue;
      }
      if (node.kind != ast::ItemKind::Impl) {
        continue;
      }
      const ast::ItemImpl& impl = node.payload.get<ast::ItemImpl>();
      for (ast::ItemIdx method : impl.methods) {
        const ast::ItemNode& method_node = ast.items[method];
        if (!method_node.is_pub) {
          continue;
        }
        const ast::ItemFn& fn = method_node.payload.get<ast::ItemFn>();
        if (fn.is_comp || (impl.params.empty() && fn.generic.empty())) {
          continue;
        }
        const ir::FunctionIdx body = parametric_body(method);
        summary.push_back(ir::SummaryEntry{
            .function = body,
            .name = strings.intern_name(fn.name.name),
            .path = path,
            .owner = impl_owner_of(pkg, decls, ast, state, strings, mod, item),
            .kind = takes_receiver(ast, fn) ? ir::SummaryKind::Method
                                            : ir::SummaryKind::Assoc,
            .needs_body = !body.is_valid()});
      }
    }
  }
  return summary;
}

}  // namespace

base::Result<LoweredPackage, diag::Reported> lower_package(
    analyzer::CheckedPackage package,
    ir::PointerWidth width,
    std::string_view arch,
    ast::AstArena& ast,
    ir::SymbolTable& strings,
    diag::DiagBag& bag,
    debug::Profiler* profiler,
    const source::SourceManager* sources,
    usize max_functions,
    std::optional<analyzer::CheckedPackage>* checked_out,
    ir::StorageState* recovered_types_out,
    bool asserts) {
  Lowerer lowerer(std::move(package), width, arch, ast, strings, bag,
                  max_functions, profiler);
  lowerer.sources = sources;
  lowerer.asserts = asserts;
  const auto give_back = [&] {
    if (checked_out != nullptr) {
      checked_out->emplace(std::move(lowerer.pkg));
    }
  };
  const auto keep_types = [&](ir::StorageState state) {
    if (recovered_types_out != nullptr) {
      *recovered_types_out = std::move(state);
    }
  };
  // A dependency with no sources carries its generic bodies in the
  // summary: merging them before any body is lowered keeps every index
  // this build hands out after the merged tables, so the pass can clone
  // a carried body beside the dependent's own code.
  for (u32 m = 0; m < static_cast<u32>(lowerer.pkg.tree.modules.size()); ++m) {
    if (lowerer.pkg.tree.modules[m]->is_summary &&
        lowerer.pkg.tree.modules[m]->summary_storage != nullptr) {
      lowerer.merge_summary_module(m);
    }
  }
  if (lowerer.failed) {
    keep_types(std::move(lowerer.builder).take_state());
    give_back();
    return base::make_err(diag::Reported{});
  }
  lowerer.run();
  if (lowerer.failed) {
    keep_types(std::move(lowerer.builder).take_state());
    give_back();
    return base::make_err(diag::Reported{});
  }
  std::vector<std::vector<ir::SummaryField>> summary_fields;
  std::vector<ir::SummaryEntry> summary =
      collect_summary(lowerer.pkg, ast, lowerer.fns, lowerer.builder.state(),
                      strings, summary_fields);
  // A public associated const crosses the package boundary as a typed
  // immutable. Its initializer was checked in the declaring module, so
  // evaluate it there and let the summary row name the value by index;
  // the row's `function` field is an immutable index for this kind.
  for (u32 mod = 0; mod < lowerer.pkg.modules.size(); ++mod) {
    if (!is_own_module(lowerer.pkg.tree, mod)) {
      continue;
    }
    for (const analyzer::CheckedModule::AssociatedConstInfo& info :
         lowerer.pkg.modules[mod].associated_consts) {
      if (!info.is_pub || info.module != mod) {
        continue;
      }
      auto evaluated = lowerer.comp_.evaluate_item(info.module, info.init,
                                                   analyzer::NO_INST);
      if (evaluated.is_err()) {
        continue;
      }
      comp::CompVal value = std::move(evaluated).unwrap();
      if (value.value.tag != comp::CompValue::Tag::Int &&
          value.value.tag != comp::CompValue::Tag::Bool) {
        continue;
      }
      const u64 bits = value.value.tag == comp::CompValue::Tag::Bool
                           ? (value.value.bool_value ? 1u : 0u)
                           : value.value.int_value;
      const ir::Immutable imm =
          immutable_from_u64(lowerer.tag_of(info.type), info.type, bits);
      const ir::ImmutableIdx index = lowerer.builder.immutable(imm);
      summary.push_back(ir::SummaryEntry{
          .function = ir::FunctionIdx(index.idx),
          .name = strings.intern_name(info.name),
          .path = strings.intern_name(lowerer.pkg.tree.modules[mod]->path),
          .owner = info.owner,
          .kind = ir::SummaryKind::Const,
      });
    }
  }
  // Side tables move out before the builder, which finish() consumes. The
  // spans are one per instruction, so they are renumbered with the table.
  lowerer.compact_instrs();
  // The artifact carries the trait tables, and the analyzer measured a
  // type only when its own build ended one; re-derive them over the
  // whole storage so a dependent inherits an answer for every type a
  // carried body can name.
  lowerer.complete_traits();
  // Each struct type's field names, from the declaration its origin
  // type came from: an instantiation's types were substituted, its
  // field names were not.
  std::vector<std::vector<std::string_view>> struct_field_names;
  {
    const ir::StorageState& state = lowerer.builder.state();
    struct_field_names.assign(state.struct_types.size(), {});
    for (const ir::TypeIdx type : state.types.idx_range()) {
      const ir::TypeNode& node = state.types[type];
      if (node.tag != ir::TypeTag::Struct) {
        continue;
      }
      u32 origin = type.idx;
      if (type.idx < lowerer.type_origins_.size() &&
          lowerer.type_origins_[type.idx] != base::INVALID_IDX) {
        origin = lowerer.type_origins_[type.idx];
      }
      const auto found = lowerer.structs_.find(origin);
      if (found != lowerer.structs_.end()) {
        struct_field_names[node.as_struct().idx] = found->second->fields;
      }
    }
  }
  std::vector<diag::Span> spans = std::move(lowerer.instr_spans_);
  std::vector<u32> traces = std::move(lowerer.instr_traces_);
  std::vector<std::vector<diag::Span>> specialization_traces =
      std::move(lowerer.specialization_traces_);
  std::vector<LoweredPackage::AddrInfo> addrs = std::move(lowerer.addr_names_);
  std::vector<LoweredPackage::DebugVar> debug_vars =
      std::move(lowerer.debug_vars_);
  std::vector<LoweredPackage::DebugScope> debug_scopes =
      std::move(lowerer.debug_scopes_);
  std::vector<diag::Span> func_spans = std::move(lowerer.func_spans_);
  // The borrow pass reads both tables through the lowered package, so
  // they travel with it; the lowerer itself is moved into finish()
  // below.
  std::vector<u32> type_origins = std::move(lowerer.type_origins_);
  std::vector<u8> not_movable = std::move(lowerer.pkg.not_movable);
  const usize prelude_functions = lowerer.prelude_functions_;
  std::vector<u8> needs_drop = std::move(lowerer.pkg.needs_drop);
  base::Result<ir::VerifiedStorage, ir::VerificationError> built =
      std::move(lowerer).finish(recovered_types_out);
  if (built.is_err()) {
    const ir::VerificationError error = std::move(built).unwrap_err();
    const u32 index = bag.emit<i18n::Key::LowerIrVerificationFailed>(
        DiagCode::Internal, diag::Span{});
    (void)index;
    const diag::Diagnostic diag = error.to_diagnostic();
    fmt::memory_buffer rendered;
    diag::render(diag, rendered);
    DLOG("verify failure: {} at index {}",
         std::string_view(rendered.data(), rendered.size()), error.index);
    give_back();
    return base::make_err(diag::Reported{});
  }
  ir::VerifiedStorage storage = std::move(built).unwrap();
  LoweredPackage lowered{std::move(storage),
                         std::move(spans),
                         std::move(specialization_traces),
                         std::move(traces),
                         std::move(addrs),
                         prelude_functions,
                         std::move(summary),
                         std::move(summary_fields),
                         std::move(type_origins),
                         std::move(not_movable),
                         std::move(needs_drop),
                         std::move(debug_vars),
                         std::move(debug_scopes),
                         std::move(func_spans),
                         std::move(struct_field_names)};
  give_back();
  return base::make_ok(std::move(lowered));
}

}  // namespace lowering
