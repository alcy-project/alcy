// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "codegen/direct/aarch64/selector.h"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "codegen/backend.h"
#include "codegen/direct/aarch64/frame.h"
#include "codegen/direct/aarch64/isa.h"
#include "codegen/direct/aarch64/materialize.h"
#include "codegen/direct/aarch64/minst.h"
#include "codegen/direct/selector_base.h"
#include "codegen/direct_asm.h"
#include "diag/span.h"
#include "i18n/messages.h"
#include "ir/block.h"
#include "ir/block_param.h"
#include "ir/common.h"
#include "ir/inline_asm.h"
#include "ir/opcode.h"
#include "ir/operand.h"
#include "ir/parametric.h"
#include "ir/storage.h"
#include "ir/symbol_table.h"
#include "ir/type.h"
#include "ir/type_util.h"
#include "overlay/overlay.h"
#include "symbol/mangle.h"

namespace codegen::direct::aarch64 {

// A value that crosses a call in two integer registers: a string's
// pointer and length, a slice's base and count, a function's code and
// environment.
constexpr bool is_two_word(const ir::TypeTag tag) {
  return tag == ir::TypeTag::Str || tag == ir::TypeTag::Func ||
         tag == ir::TypeTag::Slice;
}
namespace {

enum class Passage : u8 { Register, TwoWord, ByAddress };

constexpr bool is_float_tag(const ir::TypeTag tag) {
  return tag == ir::TypeTag::F32 || tag == ir::TypeTag::F64;
}

constexpr bool is_integer_tag(const ir::TypeTag tag) {
  return tag == ir::TypeTag::I1 || tag == ir::TypeTag::I8 ||
         tag == ir::TypeTag::I16 || tag == ir::TypeTag::I32 ||
         tag == ir::TypeTag::I64 || tag == ir::TypeTag::Isize ||
         tag == ir::TypeTag::U8 || tag == ir::TypeTag::U16 ||
         tag == ir::TypeTag::U32 || tag == ir::TypeTag::U64 ||
         tag == ir::TypeTag::Usize || tag == ir::TypeTag::Ptr ||
         tag == ir::TypeTag::Char || tag == ir::TypeTag::Rune;
}

constexpr bool is_signed_integer_tag(const ir::TypeTag tag) {
  return tag == ir::TypeTag::I8 || tag == ir::TypeTag::I16 ||
         tag == ir::TypeTag::I32 || tag == ir::TypeTag::I64 ||
         tag == ir::TypeTag::Isize;
}

// The registers an inline asm may name on this target, by spelling. The
// checker and the lowering have already rejected everything else, so a
// miss here is a bug, not user input.
constexpr std::pair<std::string_view, Reg> ASM_REGISTERS[] = {
    {"sp", SP},        {"x0", Reg::X0},   {"x1", Reg::X1},   {"x2", Reg::X2},
    {"x3", Reg::X3},   {"x4", Reg::X4},   {"x5", Reg::X5},   {"x6", Reg::X6},
    {"x7", Reg::X7},   {"x8", Reg::X8},   {"x9", Reg::X9},   {"x10", Reg::X10},
    {"x11", Reg::X11}, {"x12", Reg::X12}, {"x13", Reg::X13}, {"x14", Reg::X14},
    {"x15", Reg::X15}, {"x16", Reg::X16}, {"x17", Reg::X17}, {"x18", Reg::X18},
    {"x19", Reg::X19}, {"x20", Reg::X20}, {"x21", Reg::X21}, {"x22", Reg::X22},
    {"x23", Reg::X23}, {"x24", Reg::X24}, {"x25", Reg::X25}, {"x26", Reg::X26},
    {"x27", Reg::X27}, {"x28", Reg::X28}, {"x29", Reg::X29}, {"x30", Reg::X30},
};

const Reg* asm_register(const std::string_view name) {
  for (const auto& [spelling, reg] : ASM_REGISTERS) {
    if (spelling == name) {
      return &reg;
    }
  }
  return nullptr;
}

// The instructions the direct backend assembles on its own: the system
// call and a multi-byte no-op, in the template's exact spelling. Anything
// else belongs to the LLVM backend.
constexpr std::pair<std::string_view, MOp> ASM_WHITELIST[] = {
    {"svc", MOp::Svc},
    {"nop", MOp::Nop},
};

const std::optional<MOp> asm_op_of(const std::string_view line) {
  for (const auto& [spelling, op] : ASM_WHITELIST) {
    if (line == spelling) {
      return op;
    }
  }
  return std::nullopt;
}

class Selector final
    : public SelectorBase<Selector,
                          Body,
                          Operand,
                          SymbolRef,
                          i18n::Key::CodegenAarch64Unsupported> {
 public:
  explicit Selector(const SelectContext& context)
      : SelectorBase<Selector,
                     Body,
                     Operand,
                     SymbolRef,
                     i18n::Key::CodegenAarch64Unsupported>(context) {}

  // The SelectorBase hooks. What a new vreg records beyond its type.
  void record_vreg(const u32 index,
                   const ir::RegisterIdx reg,
                   const ir::TypeIdx type) {
    const ir::TypeLayout layout = storage_.layout_of(type, width_);
    body_.vreg_sizes.push_back(static_cast<u32>(layout.size));
    const ir::TypeTag tag = storage_.types()[type.idx].tag;
    const bool unsig = tag == ir::TypeTag::U8 || tag == ir::TypeTag::U16 ||
                       tag == ir::TypeTag::U32 || tag == ir::TypeTag::U64 ||
                       tag == ir::TypeTag::Usize || tag == ir::TypeTag::Char ||
                       tag == ir::TypeTag::Ptr;
    body_.vreg_signed.push_back(!unsig);
    body_.vreg_float.push_back(is_float_tag(tag));
    if (alloca_regs_.contains(reg.idx)) {
      alloca_storage_.insert(index);
    }
  }

  void note_alloca(const ir::Instruction& instr) {
    alloca_regs_.insert(instr.dst.idx);
  }

  void note_sret() {
    body_.uses_sret = true;
    body_.vreg_sizes.push_back(8);
    body_.vreg_signed.push_back(false);
    body_.vreg_float.push_back(false);
  }

  void after_labels() { return_label_ = body_.label_count++; }

  void push_nop() { push(make_inst(MOp::Nop, 8)); }

  void finish_body() {
    MInst at_return = make_inst(MOp::Nop, 8);
    at_return.label = return_label_;
    push(at_return);
  }

  bool receive_entry_params(const ir::Block& block);
  bool emit_inner(const ir::Instruction& instr,
                  const diag::Span span,
                  const overlay::Entry* check);
  bool emit_post_check(const ir::Instruction& instr,
                       const overlay::Entry& check);

 private:
  Operand dst_of(const ir::Instruction& instr) {
    return Operand{
        VReg{vreg_of(instr.dst, storage_.registers()[instr.dst].type)}};
  }

  const ir::Operand& at(const ir::Instruction& instr, const u32 index) {
    return storage_.operands()[instr.operands.head() + index];
  }

  std::optional<Operand> scalar_of(const ir::Operand& operand) {
    if (operand.is<ir::RegisterIdx>()) {
      return Operand{VReg{vreg_of(operand.as_register(), operand.type)}};
    }
    if (operand.is<ir::ImmutableIdx>()) {
      const ir::Immutable& value =
          storage_.immutables()[operand.as_immutable()];
      const ir::TypeTag tag = storage_.types()[operand.type.idx].tag;
      if (is_integer_tag(tag)) {
        return Operand{Imm{static_cast<i64>(value.as_u64_integer(tag))}};
      }
      if (tag == ir::TypeTag::F32 || tag == ir::TypeTag::F64) {
        const u64 bits = value.as_u64_bits(tag);
        const u32 bytes = tag == ir::TypeTag::F32 ? 4 : 8;
        // The selector tries the FMOV immediate first: a normalized
        // mantissa with an exponent in [-3, 4] rides the instruction.
        u8 encoding = 0;
        const bool short_form =
            bytes == 4
                ? fmov_imm8_f32(std::bit_cast<f32>(static_cast<u32>(bits)),
                                encoding)
                : fmov_imm8_f64(std::bit_cast<f64>(bits), encoding);
        // Alternate the register pairs so two literals in one
        // instruction do not overwrite each other. The value registers
        // sit outside the allocator's float pool: its destination load
        // into pool[0] would otherwise overwrite the first literal.
        const u32 pair = float_literal_count_++;
        const Reg value_reg = pair % 2 == 0 ? Reg::V24 : Reg::V25;
        if (short_form) {
          push(make_inst(MOp::FmovImm, static_cast<u8>(bytes),
                         Operand{value_reg}, Operand{Imm{encoding}}));
          return Operand{value_reg};
        }
        const std::string data(reinterpret_cast<const char*>(&bits), bytes);
        const SymbolRef symbol = string_ref(rodata_.name(rodata_.intern(data)));
        // Materialize the literal through fixed scratch registers so the
        // allocator does not mistake the address temp for a slot.
        const Reg addr = pair % 2 == 0 ? IP0 : IP1;
        push(make_inst(MOp::LoadAddr, 8, Operand{addr}, Operand{symbol}));
        push(make_inst(MOp::LdrF, static_cast<u8>(bytes), Operand{value_reg},
                       Operand{make_mem(RegRef{addr}, 0)}));
        return Operand{value_reg};
      }
    }
    if (operand.is<ir::ExternalFunctionIdx>()) {
      const auto& fn =
          storage_.external_functions()[operand.as_external_function()];
      return Operand{string_ref(std::string(strings_.get(fn.meta.name)))};
    }
    return std::nullopt;
  }

  Operand place_of(const ir::Operand& pointer) {
    const ir::RegisterIdx reg = pointer.as_register();
    if (alloca_regs_.contains(reg.idx)) {
      const u32 vreg = vreg_of(reg, storage_.registers()[reg.idx].type);
      return Operand{SlotRef{vreg, 0}};
    }
    // A pointer held in a register names memory through that register;
    // it is a pointer whatever pointee its place names, so bind it as
    // one rather than sizing the slot for the pointee.
    const u32 vreg = vreg_of(reg, ir::primitive_idx(ir::TypeTag::Ptr));
    return Operand{make_mem(RegRef{VReg{vreg}}, 0)};
  }

  void push(MInst inst) {
    // `label_` is already the label id assigned to this block in run().
    // A synthetic label set by a comparison must not be overwritten.
    if (!placed_) {
      if (inst.label == MInst::NO_LABEL) {
        inst.label = label_;
      } else {
        MInst boundary = make_inst(MOp::Nop, 8);
        boundary.label = label_;
        body_.insts.push_back(boundary);
      }
      placed_ = true;
    }
    body_.insts.push_back(inst);
  }

  // Brings a pointer operand into a register. An `alloca` names its
  // slot as the storage, so the value a scalar read asks for is the
  // slot's address; the slot itself never holds it, and reading it
  // would yield stale frame bytes.
  void emit_pointer_into(const ir::Operand& operand,
                         const Operand& scalar,
                         const Reg into) {
    if (operand.is<ir::RegisterIdx>()) {
      const u32 vreg = vreg_of(operand.as_register(), operand.type);
      if (alloca_storage_.contains(vreg)) {
        push(make_inst(MOp::Addr, 8, Operand{into}, Operand{SlotRef{vreg, 0}}));
        return;
      }
    }
    emit_move(Operand{into}, scalar);
  }

  void emit_move(Operand dst, Operand src, u8 width = 8) {
    if (const SymbolRef* symbol = std::get_if<SymbolRef>(&src)) {
      push(make_inst(MOp::LoadAddr, width, dst, Operand{*symbol}));
      return;
    }
    if (const Imm* value = std::get_if<Imm>(&src); value != nullptr) {
      // A constant rides the MovImm pseudo; a physical-register
      // destination gets the mov chain inline, a vreg destination is
      // expanded by the allocator into its own pool register.
      if (const Reg* dst_reg = std::get_if<Reg>(&dst); dst_reg != nullptr) {
        std::vector<MInst> seq;
        emit_materialize(seq, *dst_reg, value->value);
        for (const MInst& inst : seq) {
          push(inst);
        }
        return;
      }
      push(make_inst(MOp::MovImm, width, dst, src));
      return;
    }
    // A register move, never an add-immediate: register 31 is the
    // stack pointer in the immediate encodings, so an add off the
    // zero register would copy the stack address instead.
    push(make_inst(MOp::MovReg, width, dst, src));
  }

  static MOp load_of(u8 width, ir::TypeTag tag = ir::TypeTag::I64) {
    const bool uns = ir::is_unsigned_integer_type(tag);
    switch (width) {
      case 1: return uns ? MOp::Ldrb : MOp::Ldrsb;
      case 2: return uns ? MOp::Ldrh : MOp::Ldrsh;
      case 4: return uns ? MOp::Ldr : MOp::Ldrsw;
      default: return MOp::Ldr;
    }
  }
  // The access width an instruction carries: the sign-extending forms
  // answer a 64-bit register, the rest the bytes they move. A width
  // between the word forms (5-7 bytes) rides the 64-bit form: the
  // slot is word-sized and cleared on narrow stores, so the extra
  // bytes read as zero, exactly as the riscv64 load does.
  static u8 load_width(const MOp op, const u8 narrow) {
    switch (op) {
      case MOp::Ldrsb:
      case MOp::Ldrsh:
      case MOp::Ldrsw: return 8;
      default: return narrow > 4 && narrow < 8 ? 8 : narrow;
    }
  }
  static MOp store_of(u8 width) {
    switch (width) {
      case 1: return MOp::Strb;
      case 2: return MOp::Strh;
      case 4: return MOp::Str;
      default: return MOp::Str;
    }
  }
  u8 store_width(const ir::Operand& value) {
    const ir::TypeLayout layout = storage_.layout_of(value.type, width_);
    return static_cast<u8>(std::min<u64>(layout.size, 8));
  }
  Passage passage_of(ir::TypeIdx type) const {
    const ir::TypeTag tag = storage_.types()[type.idx].tag;
    if (is_aggregate_tag(tag)) {
      return Passage::ByAddress;
    }
    if (tag == ir::TypeTag::Ref || tag == ir::TypeTag::MutRef) {
      const ir::TypeIdx pointee =
          storage_.ref_types()[storage_.types()[type.idx].as_ref()].pointee;
      if (storage_.types()[pointee.idx].tag == ir::TypeTag::Slice) {
        return Passage::TwoWord;
      }
    }
    if (tag == ir::TypeTag::Func &&
        storage_.func_types()[storage_.types()[type.idx].as_func()]
                .convention == ir::CallingConvention::C) {
      // A C convention function value is the code pointer alone.
      return Passage::Register;
    }
    if (is_two_word(tag)) {
      return Passage::TwoWord;
    }
    return Passage::Register;
  }
  static Operand shift_place(const Operand& place, i32 off) {
    if (const SlotRef* s = std::get_if<SlotRef>(&place)) {
      return Operand{SlotRef{s->vreg, s->offset + off}};
    }
    if (const Mem* m = std::get_if<Mem>(&place)) {
      return Operand{make_mem(m->base, m->disp + off)};
    }
    return place;
  }
  // Materialize an address into a register. A displacement too large for
  // the immediate forms is built as a separate value; leaving it in the
  // memory operand would truncate it into unrelated instruction bits.
  void emit_address(Reg out, const Operand& place, Reg temp) {
    if (const SlotRef* slot = std::get_if<SlotRef>(&place)) {
      push(make_inst(MOp::Addr, 8, Operand{out}, Operand{*slot}));
      return;
    }
    Operand base = Operand{ZERO};
    i64 disp = 0;
    if (const Mem* mem = std::get_if<Mem>(&place)) {
      disp = mem->disp;
      if (mem->base.has_value()) {
        if (const Reg* reg = std::get_if<Reg>(&*mem->base)) {
          base = Operand{*reg};
        } else if (const VReg* vreg = std::get_if<VReg>(&*mem->base)) {
          base = Operand{*vreg};
        }
      }
    } else if (const VReg* vreg = std::get_if<VReg>(&place)) {
      base = Operand{*vreg};
    } else if (const Reg* reg = std::get_if<Reg>(&place)) {
      base = Operand{*reg};
    }
    if (std::holds_alternative<Reg>(base) && std::get<Reg>(base) == ZERO) {
      // No base register: the displacement is the address itself.
      std::vector<MInst> seq;
      emit_materialize(seq, out, disp);
      for (const MInst& inst : seq) {
        push(inst);
      }
      return;
    }
    if (fits_add_imm(disp)) {
      push(make_inst(MOp::Addi, 8, Operand{out}, base, Operand{Imm{disp}}));
      return;
    }
    emit_materialize(body_, temp, disp);
    push(make_inst(MOp::Add, 8, Operand{out}, base, Operand{temp}));
  }

  void emit_copy(const Operand& dst, const Operand& src, u64 size) {
    constexpr Reg SRC_CURSOR = Reg::X19;
    constexpr Reg DST_CURSOR = Reg::X20;
    constexpr Reg WORD = Reg::X23;
    constexpr Reg TEMP = Reg::X24;
    emit_address(SRC_CURSOR, src, TEMP);
    emit_address(DST_CURSOR, dst, TEMP);
    u64 off = 0;
    for (; off + 8 <= size; off += 8) {
      push(make_inst(MOp::Ldr, 8, Operand{WORD},
                     Operand{make_mem(RegRef{SRC_CURSOR}, 0)}));
      push(make_inst(MOp::Str, 8, Operand{WORD},
                     Operand{make_mem(RegRef{DST_CURSOR}, 0)}));
      push(make_inst(MOp::Addi, 8, Operand{SRC_CURSOR}, Operand{SRC_CURSOR},
                     Operand{Imm{8}}));
      push(make_inst(MOp::Addi, 8, Operand{DST_CURSOR}, Operand{DST_CURSOR},
                     Operand{Imm{8}}));
    }
    for (; off < size; ++off) {
      push(make_inst(MOp::Ldrb, 1, Operand{WORD},
                     Operand{make_mem(RegRef{SRC_CURSOR}, 0)}));
      push(make_inst(MOp::Strb, 1, Operand{WORD},
                     Operand{make_mem(RegRef{DST_CURSOR}, 0)}));
      push(make_inst(MOp::Addi, 8, Operand{SRC_CURSOR}, Operand{SRC_CURSOR},
                     Operand{Imm{1}}));
      push(make_inst(MOp::Addi, 8, Operand{DST_CURSOR}, Operand{DST_CURSOR},
                     Operand{Imm{1}}));
    }
  }

  // Store a word (address or immediate) at a displacement from a place.
  void emit_store_addr(const Operand& place,
                       const i32 disp,
                       const Operand& value) {
    if (const SlotRef* slot = std::get_if<SlotRef>(&place); slot != nullptr) {
      push(make_inst(MOp::Str, 8, value,
                     Operand{SlotRef{slot->vreg, slot->offset + disp}}));
    } else if (const Mem* mem = std::get_if<Mem>(&place); mem != nullptr) {
      push(make_inst(MOp::Str, 8, value,
                     Operand{make_mem(mem->base, mem->disp + disp)}));
    } else if (const VReg* vreg = std::get_if<VReg>(&place); vreg != nullptr) {
      push(make_inst(MOp::Str, 8, value,
                     Operand{make_mem(RegRef{*vreg}, disp)}));
    }
  }

  // A compare-branch pair: the flags come from a Cmp against the
  // register or encodable immediate, the branch from the condition.
  void emit_cmp_branch(const Operand& lhs,
                       const Operand& rhs,
                       const Cond cond,
                       const u32 target) {
    if (std::holds_alternative<Imm>(rhs) || std::holds_alternative<Imm>(lhs)) {
      // Cmp takes the immediate as its second operand; a constant on
      // the left flips the condition instead.
      if (std::holds_alternative<Imm>(lhs)) {
        const Imm flipped = std::get<Imm>(lhs);
        MInst cmp = make_inst(MOp::Cmp, 8, rhs, Operand{flipped});
        push(cmp);
        MInst branch = make_inst(MOp::Bcond, 8, Operand{Label{target}});
        branch.cond = mirror(cond);
        push(branch);
        return;
      }
      push(make_inst(MOp::Cmp, 8, lhs, rhs));
      MInst branch = make_inst(MOp::Bcond, 8, Operand{Label{target}});
      branch.cond = cond;
      push(branch);
      return;
    }
    push(make_inst(MOp::Cmp, 8, lhs, rhs));
    MInst branch = make_inst(MOp::Bcond, 8, Operand{Label{target}});
    branch.cond = cond;
    push(branch);
  }

  // The condition that reads a reversed comparison the same way.
  static Cond mirror(const Cond cond) {
    switch (cond) {
      case Cond::Eq: return Cond::Eq;
      case Cond::Ne: return Cond::Ne;
      case Cond::Lt: return Cond::Gt;
      case Cond::Le: return Cond::Ge;
      case Cond::Gt: return Cond::Lt;
      case Cond::Ge: return Cond::Le;
      case Cond::Cc: return Cond::Hi;
      case Cond::Cs: return Cond::Ls;
      case Cond::Hi: return Cond::Cc;
      case Cond::Ls: return Cond::Cs;
      default: return cond;
    }
  }

  // A typed projection: operands are [base, 0, index...]. Answer the
  // byte displacement from the base and the type of the element reached.
  i64 projection_offset(const ir::Instruction& instr,
                        const u32 count,
                        ir::TypeIdx& type) {
    i64 offset = 0;
    for (u32 idx = 1; idx < count; ++idx) {
      const ir::Operand& step = at(instr, idx);
      if (!step.is<ir::ImmutableIdx>()) {
        return 0;
      }
      const ir::Immutable& imm = storage_.immutables()[step.as_immutable()];
      const i64 value = static_cast<i64>(
          imm.as_u64_integer(storage_.types()[step.type.idx].tag));
      if (idx == 1) {
        // The first index steps over the base object itself; it is zero.
        if (value != 0) {
          return 0;
        }
        // A reference's first projection dereferences it, so later
        // indices step over the pointee's fields, not the pointer word.
        const ir::TypeTag base = storage_.types()[type.idx].tag;
        if (base == ir::TypeTag::Ref || base == ir::TypeTag::MutRef ||
            base == ir::TypeTag::Ptr || base == ir::TypeTag::RawPtr ||
            base == ir::TypeTag::RawMutPtr) {
          type =
              storage_.ref_types()[storage_.types()[type.idx].as_ref()].pointee;
        }
        continue;
      }
      const ir::TypeTag tag = storage_.types()[type.idx].tag;
      if (tag == ir::TypeTag::Struct || tag == ir::TypeTag::Tuple) {
        const ir::TypeIdxRange fields =
            tag == ir::TypeTag::Struct
                ? storage_
                      .struct_types()[storage_.types()[type.idx].as_struct()]
                      .fields
                : storage_.tuple_types()[storage_.types()[type.idx].as_tuple()]
                      .elements;
        if (value < 0 || static_cast<u32>(value) >= fields.size()) {
          return 0;
        }
        const auto hints =
            tag == ir::TypeTag::Struct
                ? ir::field_hints_of(
                      storage_.state(),
                      storage_.struct_types()[storage_.types()[type.idx]
                                                  .as_struct()])
                : std::pair<const ir::TypeLayoutHints*, u32>{nullptr, 0};
        offset += static_cast<i64>(
            ir::field_offset(storage_.state(), fields, static_cast<u32>(value),
                             width_, hints.first, hints.second));
        type = fields[value];
      } else if (tag == ir::TypeTag::Array) {
        const ir::ArrayType& array =
            storage_.array_types()[storage_.types()[type.idx].as_array()];
        offset += static_cast<i64>(
            storage_.layout_of(array.element, width_).size * value);
        type = array.element;
      } else if (passage_of(type) == Passage::TwoWord) {
        // A fat pointer (str, slice) is projected one eight-byte word
        // at a time, not by its whole sixteen-byte layout size.
        offset += value * 8;
      } else {
        offset +=
            static_cast<i64>(storage_.layout_of(type, width_).size) * value;
      }
    }
    return offset;
  }

  void emit_panic_call(std::string_view message, str::StringPoolId site);
  bool emit_check_prelude(const ir::Instruction& instr,
                          const overlay::Entry& check);
  bool emit_overflow_check(const ir::Instruction& instr,
                           const overlay::Entry& check,
                           Operand lhs,
                           Operand rhs);
  bool emit_float_to_int_cast(const ir::Instruction& instr,
                              const Operand& value,
                              ir::TypeTag src_tag,
                              ir::TypeTag dst_tag);
  bool emit_call(const ir::Instruction& instr, const diag::Span span);
  // The inline asm expression: moves the operands into the named
  // registers, emits the whitelisted template instructions, and moves the
  // output back out.
  bool emit_asm(const ir::Instruction& instr, const diag::Span span);
  void emit_asm_imm(const Reg dst, const i64 value);

  std::unordered_set<u32> alloca_storage_;
  std::unordered_set<u32> alloca_regs_;
  std::unordered_map<u32, ir::TypeIdx> pointee_of_vreg_;
  u32 return_label_ = MInst::NO_LABEL;
  u32 float_literal_count_ = 0;
};

bool Selector::receive_entry_params(const ir::Block& block) {
  u32 arg = 0;
  u32 next_float = 0;
  u32 stack_offset = 0;
  // Arguments past the register count arrive just above the caller's
  // frame pointer; the word at [fp] is the previous fp and [fp+8] the
  // return address, so stack arguments begin at [fp+16].
  const auto from_stack = [&]() {
    const Operand slot =
        Operand{make_mem(RegRef{FP}, static_cast<i32>(16 + stack_offset))};
    stack_offset += 8;
    return slot;
  };
  if (sret_vreg_ != NO_SRET) {
    // The indirect-result pointer arrives in x8, beside the argument
    // registers, and rides x28 for the whole body.
    emit_move(Operand{SRET_HOLD}, Operand{SRET_REG});
  }
  for (const ir::BlockParamIdx param_idx : block.block_params) {
    const ir::BlockParam& param = storage_.block_params()[param_idx];
    const u32 vreg = vreg_of(param.reg, param.type);
    const ir::TypeTag tag = storage_.types()[param.type.idx].tag;
    if (passage_of(param.type) == Passage::ByAddress) {
      alloca_storage_.insert(vreg);
      const Operand source = arg >= ARG_REG_COUNT
                                 ? from_stack()
                                 : Operand{make_mem(RegRef{ARG_REGS[arg]}, 0)};
      if (arg < ARG_REG_COUNT) {
        ++arg;
      }
      emit_copy(Operand{SlotRef{vreg, 0}}, source,
                storage_.layout_of(param.type, width_).size);
      continue;
    }
    if (is_float_tag(tag)) {
      const u8 w = tag == ir::TypeTag::F32 ? 4 : 8;
      if (next_float >= ARG_FREG_COUNT) {
        push(make_inst(MOp::LdrF, w, Operand{Reg::V0},
                       Operand{make_mem(RegRef{FP},
                                        static_cast<i32>(16 + stack_offset))}));
        push(make_inst(MOp::StrF, w, Operand{Reg::V0},
                       Operand{SlotRef{vreg, 0}}));
        stack_offset += 8;
        continue;
      }
      push(make_inst(MOp::StrF, w, Operand{ARG_FREGS[next_float]},
                     Operand{SlotRef{vreg, 0}}));
      ++next_float;
      continue;
    }
    if (passage_of(param.type) == Passage::TwoWord) {
      if (arg + 1 >= ARG_REG_COUNT) {
        const Operand low = from_stack();
        (void)from_stack();
        push(make_inst(MOp::Ldr, 8, Operand{T0}, low));
        push(make_inst(MOp::Str, 8, Operand{T0}, Operand{SlotRef{vreg, 0}}));
        push(make_inst(MOp::Ldr, 8, Operand{T0}, from_stack()));
        push(make_inst(MOp::Str, 8, Operand{T0}, Operand{SlotRef{vreg, 8}}));
        alloca_storage_.insert(vreg);
        continue;
      }
      // The words live in this vreg's own slot; a later projection
      // reads the slot rather than dereferencing the first word.
      alloca_storage_.insert(vreg);
      push(make_inst(MOp::Str, 8, Operand{ARG_REGS[arg++]},
                     Operand{SlotRef{vreg, 0}}));
      push(make_inst(MOp::Str, 8, Operand{ARG_REGS[arg++]},
                     Operand{SlotRef{vreg, 8}}));
    } else {
      if (arg >= ARG_REG_COUNT) {
        push(make_inst(MOp::Ldr, 8, Operand{T0}, from_stack()));
        push(make_inst(MOp::Str, 8, Operand{T0}, Operand{SlotRef{vreg, 0}}));
        alloca_storage_.insert(vreg);
      } else {
        emit_move(Operand{VReg{vreg}}, Operand{ARG_REGS[arg++]});
      }
    }
  }
  return true;
}

MOp alu_of(const ir::Opcode op, bool& immediate, bool& remainder) {
  immediate = true;
  remainder = false;
  switch (op) {
    case ir::Opcode::IntAdd:
    case ir::Opcode::IntAddWrap: return MOp::Add;
    case ir::Opcode::IntSub:
    case ir::Opcode::IntSubWrap: return MOp::Sub;
    case ir::Opcode::IntMul:
    case ir::Opcode::IntMulWrap: return MOp::Mul;
    case ir::Opcode::IntDiv: return MOp::Sdiv;
    case ir::Opcode::UintDiv: return MOp::Udiv;
    case ir::Opcode::IntRem: remainder = true; return MOp::Sdiv;
    case ir::Opcode::UintRem: remainder = true; return MOp::Udiv;
    case ir::Opcode::And: return MOp::And;
    case ir::Opcode::Or: return MOp::Or;
    case ir::Opcode::Xor: return MOp::Eor;
    case ir::Opcode::ShiftLeft: return MOp::Lsl;
    case ir::Opcode::ArithmeticShiftRight: return MOp::Asr;
    case ir::Opcode::LogicalShiftRight: return MOp::Lsr;
    default: immediate = false; return MOp::Nop;
  }
}

i64 int_bits_of(const ir::TypeTag tag) {
  switch (tag) {
    case ir::TypeTag::I8:
    case ir::TypeTag::U8:
    case ir::TypeTag::Char: return 8;
    case ir::TypeTag::I16:
    case ir::TypeTag::U16: return 16;
    case ir::TypeTag::I32:
    case ir::TypeTag::U32:
    case ir::TypeTag::Rune: return 32;
    default: return 64;
  }
}

void Selector::emit_panic_call(const std::string_view message,
                               const str::StringPoolId site) {
  const SymbolRef text = string_ref(rodata_.name(rodata_.intern(message)));
  push(make_inst(MOp::LoadAddr, 8, Operand{A0}, Operand{text}));
  emit_move(Operand{A1}, Operand{Imm{static_cast<i64>(message.size())}});
  if (site == str::EMPTY_STRING_ID) {
    emit_move(Operand{A2}, Operand{ZERO});
    emit_move(Operand{A3}, Operand{ZERO});
  } else {
    const std::string_view where = strings_.get(site);
    const SymbolRef name = string_ref(rodata_.name(rodata_.intern(where)));
    push(make_inst(MOp::LoadAddr, 8, Operand{A2}, Operand{name}));
    emit_move(Operand{A3}, Operand{Imm{static_cast<i64>(where.size())}});
  }
  const SymbolRef panic = string_ref(::symbol::runtime_symbol("panic"));
  push(make_inst(MOp::Bl, 8, Operand{SymbolRef{panic.id}}));
}

bool Selector::emit_check_prelude(const ir::Instruction& instr,
                                  const overlay::Entry& check) {
  if (check.kind == overlay::Check::RawDeref) {
    // The null or misaligned raw-pointer deref traps, as the
    // `unreachable` instruction does: SVC #0 carries its site.
    const auto pointer = scalar_of(storage_.operands()[check.operand]);
    if (!pointer.has_value()) {
      return false;
    }
    const ir::TypeNode& pointer_type =
        storage_.types()[storage_.operands()[check.operand].type.idx];
    u64 align = 1;
    if (pointer_type.tag == ir::TypeTag::RawPtr ||
        pointer_type.tag == ir::TypeTag::RawMutPtr) {
      const ir::TypeIdx pointee =
          storage_.ref_types()[pointer_type.as_ref()].pointee;
      align = storage_.layout_of(pointee, width_).align;
    }
    const u32 ok = body_.label_count++;
    const u32 trap = body_.label_count++;
    push(make_inst(MOp::MovReg, 8, Operand{T0}, *pointer));
    push(make_inst(MOp::Cbz, 8, Operand{T0}, Operand{Label{trap}}));
    if (align > 1) {
      push(make_inst(MOp::Andi, 8, Operand{T1}, Operand{T0},
                     Operand{Imm{static_cast<i64>(align) - 1}}));
      push(make_inst(MOp::Cbnz, 8, Operand{T1}, Operand{Label{trap}}));
    }
    push(make_inst(MOp::B, 8, Operand{Label{ok}}));
    MInst hit = make_inst(MOp::Brk, 8, Operand{Imm{0}});
    hit.label = trap;
    push(hit);
    MInst join = make_inst(MOp::Nop, 8);
    join.label = ok;
    push(join);
    return true;
  }
  if (check.kind == overlay::Check::ShiftRange) {
    const ir::Operand& raw_op = check.operand.is_valid()
                                    ? storage_.operands()[check.operand]
                                    : at(instr, 1);
    auto raw = scalar_of(raw_op);
    if (!raw.has_value()) {
      return false;
    }
    const ir::TypeTag tag = storage_.types()[at(instr, 0).type.idx].tag;
    const i64 bits = int_bits_of(tag);
    const u32 ok = body_.label_count++;
    emit_move(Operand{Reg::X19}, *raw);
    emit_move(Operand{Reg::X20}, Operand{Imm{bits}});
    emit_cmp_branch(Operand{Reg::X19}, Operand{Reg::X20}, Cond::Cc, ok);
    emit_panic_call("shift out of range", check.site);
    MInst at_ok = make_inst(MOp::Nop, 8);
    at_ok.label = ok;
    push(at_ok);
  } else if (check.kind == overlay::Check::MinOverOne) {
    auto dividend = scalar_of(at(instr, 0));
    const ir::Operand& divisor_op = check.operand.is_valid()
                                        ? storage_.operands()[check.operand]
                                        : at(instr, 1);
    auto divisor = scalar_of(divisor_op);
    if (!dividend.has_value() || !divisor.has_value()) {
      return false;
    }
    const ir::TypeTag tag = storage_.types()[at(instr, 0).type.idx].tag;
    const i64 minimum = tag == ir::TypeTag::I8    ? -128
                        : tag == ir::TypeTag::I16 ? -32768
                        : tag == ir::TypeTag::I32 ? INT32_MIN
                                                  : INT64_MIN;
    const u32 ok = body_.label_count++;
    emit_move(Operand{Reg::X19}, *dividend);
    emit_move(Operand{Reg::X20}, Operand{Imm{minimum}});
    emit_cmp_branch(Operand{Reg::X19}, Operand{Reg::X20}, Cond::Ne, ok);
    emit_move(Operand{Reg::X19}, *divisor);
    emit_move(Operand{Reg::X20}, Operand{Imm{-1}});
    emit_cmp_branch(Operand{Reg::X19}, Operand{Reg::X20}, Cond::Ne, ok);
    emit_panic_call("integer overflow", check.site);
    MInst at_ok = make_inst(MOp::Nop, 8);
    at_ok.label = ok;
    push(at_ok);
  }
  return true;
}

bool Selector::emit_overflow_check(const ir::Instruction& instr,
                                   const overlay::Entry& check,
                                   Operand lhs,
                                   Operand rhs) {
  const ir::TypeTag tag = storage_.types()[at(instr, 0).type.idx].tag;
  const bool uns = ir::is_unsigned_integer_type(tag);
  const i64 bits = int_bits_of(tag);
  const u32 ok = body_.label_count++;
  constexpr Reg RESULT = Reg::X19;
  constexpr Reg LEFT = Reg::X20;
  constexpr Reg RIGHT = Reg::X23;
  constexpr Reg TEMP = Reg::X24;
  // Recompute the full-width result here: a narrow result read back from
  // its slot is zero-extended and would fail a sign-extension check.
  bool immediate = false;
  bool remainder = false;
  const MOp alu = alu_of(instr.op, immediate, remainder);
  emit_move(Operand{LEFT}, lhs);
  emit_move(Operand{RIGHT}, rhs);
  push(make_inst(alu, 8, Operand{RESULT}, Operand{LEFT}, Operand{RIGHT}));
  if (!uns && bits < 64) {
    // The wrapped result must be the sign extension of its low `bits`.
    push(make_inst(MOp::LslImm, 8, Operand{TEMP}, Operand{RESULT},
                   Operand{Imm{64 - bits}}));
    push(make_inst(MOp::AsrImm, 8, Operand{TEMP}, Operand{TEMP},
                   Operand{Imm{64 - bits}}));
    emit_cmp_branch(Operand{TEMP}, Operand{RESULT}, Cond::Eq, ok);
  } else if (!uns && instr.op == ir::Opcode::IntMul) {
    // A multiply overflows when the high half of the product differs
    // from the sign extension of the low half.
    push(make_inst(MOp::Mulh, 8, Operand{TEMP}, Operand{LEFT}, Operand{RIGHT}));
    push(make_inst(MOp::AsrImm, 8, Operand{LEFT}, Operand{RESULT},
                   Operand{Imm{63}}));
    emit_cmp_branch(Operand{TEMP}, Operand{LEFT}, Cond::Eq, ok);
  } else if (!uns) {
    // Addition overflows when the operands share a sign the result
    // lacks; subtraction overflows when they differ in sign from it.
    if (instr.op == ir::Opcode::IntSub) {
      push(
          make_inst(MOp::Eor, 8, Operand{TEMP}, Operand{LEFT}, Operand{RIGHT}));
      push(make_inst(MOp::Eor, 8, Operand{LEFT}, Operand{LEFT},
                     Operand{RESULT}));
    } else {
      push(make_inst(MOp::Eor, 8, Operand{TEMP}, Operand{LEFT},
                     Operand{RESULT}));
      push(make_inst(MOp::Eor, 8, Operand{LEFT}, Operand{RIGHT},
                     Operand{RESULT}));
    }
    push(make_inst(MOp::And, 8, Operand{TEMP}, Operand{TEMP}, Operand{LEFT}));
    emit_cmp_branch(Operand{TEMP}, Operand{ZERO}, Cond::Ge, ok);
  } else if (bits < 64) {
    // An unsigned result fits its width when the high bits are clear.
    push(make_inst(MOp::LsrImm, 8, Operand{TEMP}, Operand{RESULT},
                   Operand{Imm{bits}}));
    emit_cmp_branch(Operand{TEMP}, Operand{ZERO}, Cond::Eq, ok);
  } else if (instr.op == ir::Opcode::IntMul) {
    // An unsigned product overflows when its high word is non-zero.
    push(
        make_inst(MOp::Umulh, 8, Operand{TEMP}, Operand{LEFT}, Operand{RIGHT}));
    emit_cmp_branch(Operand{TEMP}, Operand{ZERO}, Cond::Eq, ok);
  } else if (instr.op == ir::Opcode::IntSub) {
    // Wrapping subtraction underflows when the result exceeds the left
    // operand as an unsigned value.
    emit_cmp_branch(Operand{LEFT}, Operand{RESULT}, Cond::Cs, ok);
  } else {
    // Addition wraps only when the result drops below the left operand.
    emit_cmp_branch(Operand{RESULT}, Operand{LEFT}, Cond::Cs, ok);
  }
  emit_panic_call("integer overflow", check.site);
  MInst at_ok = make_inst(MOp::Nop, 8);
  at_ok.label = ok;
  push(at_ok);
  return true;
}

bool Selector::emit_float_to_int_cast(const ir::Instruction& instr,
                                      const Operand& value,
                                      const ir::TypeTag src_tag,
                                      const ir::TypeTag dst_tag) {
  const u8 w = src_tag == ir::TypeTag::F32 ? 4 : 8;
  const bool is_bool = dst_tag == ir::TypeTag::I1;
  const bool uns = is_bool || ir::is_unsigned_integer_type(dst_tag);
  const FcvtMode mode =
      uns ? (src_tag == ir::TypeTag::F32 ? FcvtMode::F32ToIU64
                                         : FcvtMode::F64ToIU64)
          : (src_tag == ir::TypeTag::F32 ? FcvtMode::F32ToI64
                                         : FcvtMode::F64ToI64);
  const u32 bits =
      is_bool
          ? 1
          : static_cast<u32>(
                storage_.layout_of(storage_.registers()[instr.dst].type, width_)
                    .size) *
                8;
  constexpr Reg INTEGER = Reg::X19;  // outside the allocator pool
  constexpr Reg SCRATCH = Reg::X20;
  constexpr Reg EDGE = Reg::X23;
  const u32 not_nan = body_.label_count++;
  const u32 done = body_.label_count++;
  // A self-compare raises the overflow flag exactly when the value
  // is NaN, which is the zero path.
  push(make_inst(MOp::Fcmp, w, value, value));
  MInst nan_branch = make_inst(MOp::Bcond, 8, Operand{Label{not_nan}});
  nan_branch.cond = Cond::Vs;
  push(nan_branch);
  push(make_inst(MOp::Fcvt, w, Operand{INTEGER}, value, Operand{mode}));
  if (bits < 64) {
    // edge = 1 << (bits-1); max = edge-1 for signed, 2*edge-1 unsigned.
    push(make_inst(MOp::Movz, 8, Operand{SCRATCH}, Operand{Imm{1}},
                   Operand{Imm{0}}));
    push(make_inst(MOp::LslImm, 8, Operand{SCRATCH}, Operand{SCRATCH},
                   Operand{Imm{static_cast<i64>(bits - 1)}}));
    push(make_inst(MOp::Subi, 8, Operand{EDGE}, Operand{SCRATCH},
                   Operand{Imm{1}}));
    if (uns) {
      // max_u = 2*edge - 1; clamp unsigned values above it.
      push(make_inst(MOp::Add, 8, Operand{EDGE}, Operand{SCRATCH},
                     Operand{EDGE}));
    }
    const u32 keep_high = body_.label_count++;
    const u32 high_done = body_.label_count++;
    emit_cmp_branch(Operand{INTEGER}, Operand{EDGE}, uns ? Cond::Cc : Cond::Lt,
                    keep_high);
    push(make_inst(MOp::Addi, 8, Operand{INTEGER}, Operand{EDGE},
                   Operand{Imm{0}}));
    push(make_inst(MOp::B, 8, Operand{Label{high_done}}));
    MInst at_high = make_inst(MOp::Nop, 8);
    at_high.label = keep_high;
    push(at_high);
    MInst at_high_done = make_inst(MOp::Nop, 8);
    at_high_done.label = high_done;
    push(at_high_done);
    if (!uns) {
      // min_s = -(1 << (bits-1)); clamp signed values below it.
      const u32 keep_low = body_.label_count++;
      const u32 low_done = body_.label_count++;
      push(make_inst(MOp::Sub, 8, Operand{EDGE}, Operand{ZERO},
                     Operand{SCRATCH}));
      emit_cmp_branch(Operand{INTEGER}, Operand{EDGE}, Cond::Ge, keep_low);
      push(make_inst(MOp::Addi, 8, Operand{INTEGER}, Operand{EDGE},
                     Operand{Imm{0}}));
      push(make_inst(MOp::B, 8, Operand{Label{low_done}}));
      MInst at_low = make_inst(MOp::Nop, 8);
      at_low.label = keep_low;
      push(at_low);
      MInst at_low_done = make_inst(MOp::Nop, 8);
      at_low_done.label = low_done;
      push(at_low_done);
    }
  }
  push(make_inst(MOp::B, 8, Operand{Label{done}}));
  MInst at_nan = make_inst(MOp::Nop, 8);
  at_nan.label = not_nan;
  push(at_nan);
  emit_move(Operand{INTEGER}, Operand{ZERO});
  MInst at_done = make_inst(MOp::Nop, 8);
  at_done.label = done;
  push(at_done);
  emit_move(dst_of(instr), Operand{INTEGER});
  return true;
}

bool Selector::emit_post_check(const ir::Instruction& instr,
                               const overlay::Entry& check) {
  if (check.kind != overlay::Check::EnumTag || !instr.dst.is_valid()) {
    return true;
  }
  const auto disc = scalar_of(ir::Operand::from_register(
      instr.dst, ir::primitive_idx(ir::TypeTag::I32)));
  if (!disc.has_value()) {
    return false;
  }
  const u32 variants =
      overlay::enum_variant_count(storage_.state(), at(instr, 0));
  const u32 ok = body_.label_count++;
  const u32 trap = body_.label_count++;
  push(make_inst(MOp::Cmp, 8, *disc, Operand{Imm{static_cast<i64>(variants)}}));
  MInst hit_branch = make_inst(MOp::Bcond, 8, Operand{Label{trap}});
  hit_branch.cond = Cond::Cs;
  push(hit_branch);
  push(make_inst(MOp::B, 8, Operand{Label{ok}}));
  MInst hit = make_inst(MOp::Brk, 8, Operand{Imm{0}});
  hit.label = trap;
  push(hit);
  MInst join = make_inst(MOp::Nop, 8);
  join.label = ok;
  push(join);
  return true;
}

bool Selector::emit_inner(const ir::Instruction& instr,
                          const diag::Span span,
                          const overlay::Entry* check) {
  if (check != nullptr && check->kind == overlay::Check::RawDeref &&
      !emit_check_prelude(instr, *check)) {
    return false;
  }
  using O = ir::Opcode;
  switch (instr.op) {
    case O::Noop:
    case O::Drop:
    case O::ParametricDrop: return true;
    case O::Move: {
      // A bare `move` (no destination) is a lifetime mark, like a Drop.
      if (!instr.dst.is_valid()) {
        return true;
      }
      auto src = scalar_of(at(instr, 0));
      if (!src.has_value()) {
        return false;
      }
      const u64 size =
          storage_.layout_of(storage_.registers()[instr.dst].type, width_).size;
      if (size > 8 && at(instr, 0).is<ir::RegisterIdx>()) {
        const u32 dst =
            vreg_of(instr.dst, storage_.registers()[instr.dst].type);
        const u32 from = vreg_of(at(instr, 0).as_register(), at(instr, 0).type);
        alloca_storage_.insert(dst);
        emit_copy(Operand{SlotRef{dst, 0}}, Operand{SlotRef{from, 0}}, size);
      } else if (const Reg* freg = std::get_if<Reg>(&*src);
                 freg != nullptr && is_fpr(*freg)) {
        // A float literal materialized in a fixed float scratch cannot
        // ride the integer move: store it to the destination slot
        // instead, as the store path does.
        const u32 dst =
            vreg_of(instr.dst, storage_.registers()[instr.dst].type);
        push(make_inst(MOp::StrF, static_cast<u8>(size), *src,
                       Operand{SlotRef{dst, 0}}));
      } else {
        emit_move(dst_of(instr), *src);
      }
      return true;
    }
    case O::Borrow: {
      if (!at(instr, 0).is<ir::RegisterIdx>()) {
        return false;
      }
      const u32 vreg = vreg_of(at(instr, 0).as_register(), at(instr, 0).type);
      pointee_of_vreg_.insert_or_assign(
          vreg_of(instr.dst, storage_.registers()[instr.dst].type),
          pointee_of_vreg_.contains(vreg)
              ? pointee_of_vreg_.at(vreg)
              : storage_.registers()[at(instr, 0).as_register()].type);
      if (alloca_storage_.contains(vreg)) {
        push(make_inst(MOp::Addr, 8, dst_of(instr), Operand{SlotRef{vreg, 0}}));
      } else {
        // The source vreg already holds the address. place_of would turn
        // it into a Mem, which emit_move cannot encode as a copy.
        emit_move(dst_of(instr), Operand{VReg{vreg}});
      }
      return true;
    }
    case O::Ret: {
      if (instr.operands.size() != 0) {
        const ir::TypeTag ret_tag = storage_.types()[at(instr, 0).type.idx].tag;
        if (sret_vreg_ != NO_SRET && ret_tag != ir::TypeTag::Str &&
            at(instr, 0).is<ir::RegisterIdx>()) {
          const u32 vreg =
              vreg_of(at(instr, 0).as_register(), at(instr, 0).type);
          emit_copy(Operand{make_mem(RegRef{SRET_HOLD}, 0)},
                    Operand{SlotRef{vreg, 0}},
                    storage_.layout_of(at(instr, 0).type, width_).size);
        } else if (ret_tag == ir::TypeTag::Str &&
                   at(instr, 0).is<ir::ImmutableIdx>()) {
          const ir::Immutable& imm =
              storage_.immutables()[at(instr, 0).as_immutable()];
          const std::string_view text = strings_.get(imm.data.str_id_value);
          const SymbolRef symbol =
              string_ref(rodata_.name(rodata_.intern(text)));
          push(make_inst(MOp::LoadAddr, 8, Operand{A0}, Operand{symbol}));
          emit_move(Operand{A1}, Operand{Imm{static_cast<i64>(text.size())}});
        } else if (passage_of(at(instr, 0).type) == Passage::TwoWord &&
                   at(instr, 0).is<ir::RegisterIdx>()) {
          const u32 vreg =
              vreg_of(at(instr, 0).as_register(), at(instr, 0).type);
          push(make_inst(MOp::Ldr, 8, Operand{A0}, Operand{SlotRef{vreg, 0}}));
          push(make_inst(MOp::Ldr, 8, Operand{A1}, Operand{SlotRef{vreg, 8}}));
        } else if (is_float_tag(ret_tag) &&
                   at(instr, 0).is<ir::RegisterIdx>()) {
          const u8 w = ret_tag == ir::TypeTag::F32 ? 4 : 8;
          const u32 vreg =
              vreg_of(at(instr, 0).as_register(), at(instr, 0).type);
          push(make_inst(MOp::LdrF, w, Operand{ARG_FREGS[0]},
                         Operand{SlotRef{vreg, 0}}));
        } else {
          auto value = scalar_of(at(instr, 0));
          if (!value.has_value()) {
            return false;
          }
          if (is_float_tag(ret_tag)) {
            // A float literal materializes into a physical FPR; a GPR
            // move would read its number as a general-purpose register.
            emit_move(Operand{ARG_FREGS[0]}, *value,
                      ret_tag == ir::TypeTag::F32 ? 4 : 8);
          } else {
            emit_move(Operand{A0}, *value);
          }
        }
      }
      push(make_inst(MOp::B, 8, Operand{Label{return_label_}}));
      return true;
    }
    case O::Br: {
      const ir::BlockIdx target = at(instr, 0).as_block();
      const ir::Block& destination = storage_.blocks()[target];
      if (instr.operands.size() != 1 + destination.block_params.size()) {
        return false;
      }
      for (u32 param = 0; param + 1 < instr.operands.size(); ++param) {
        const ir::BlockParam& block_param =
            storage_.block_params()[destination.block_params[param]];
        const u32 dst = vreg_of(block_param.reg, block_param.type);
        const u64 size = storage_.layout_of(block_param.type, width_).size;
        auto value = scalar_of(at(instr, param + 1));
        if (!value.has_value()) {
          return false;
        }
        if (size > 8 && at(instr, param + 1).is<ir::RegisterIdx>()) {
          const u32 src = vreg_of(at(instr, param + 1).as_register(),
                                  at(instr, param + 1).type);
          alloca_storage_.insert(dst);
          emit_copy(Operand{SlotRef{dst, 0}}, Operand{SlotRef{src, 0}}, size);
        } else if (const Reg* freg = std::get_if<Reg>(&*value);
                   freg != nullptr && is_fpr(*freg)) {
          // As in the entry parameters: a float literal sits in a
          // physical FPR, which an integer move would misread.
          push(make_inst(MOp::StrF, static_cast<u8>(size), *value,
                         Operand{SlotRef{dst, 0}}));
        } else {
          emit_move(Operand{VReg{dst}}, *value);
        }
      }
      push(make_inst(MOp::B, 8, Operand{Label{label_of(target.idx)}}));
      return true;
    }
    case O::Switch: {
      // operands = [value, default, (case_imm, case_block)...].
      if (instr.operands.size() < 2) {
        return false;
      }
      auto value = scalar_of(at(instr, 0));
      if (!value.has_value()) {
        return false;
      }
      for (u32 idx = 2; idx + 1 < instr.operands.size(); idx += 2) {
        auto case_value = scalar_of(at(instr, idx));
        if (!case_value.has_value()) {
          return false;
        }
        const ir::BlockIdx target = at(instr, idx + 1).as_block();
        emit_cmp_branch(*value, *case_value, Cond::Eq, label_of(target.idx));
      }
      const ir::BlockIdx fallback = at(instr, 1).as_block();
      push(make_inst(MOp::B, 8, Operand{Label{label_of(fallback.idx)}}));
      return true;
    }
    case O::CondBr: {
      auto condition = scalar_of(at(instr, 0));
      if (!condition.has_value()) {
        return false;
      }
      const ir::BlockIdx yes = at(instr, 1).as_block();
      const ir::BlockIdx no = at(instr, 2).as_block();
      MInst branch = make_inst(MOp::Cbnz, 8, *condition,
                               Operand{Label{label_of(yes.idx)}});
      branch.width = 8;
      push(branch);
      push(make_inst(MOp::B, 8, Operand{Label{label_of(no.idx)}}));
      return true;
    }
    case O::Unreachable: {
      push(make_inst(MOp::Svc, 8, Operand{Imm{0}}));
      return true;
    }
    default: break;
  }

  bool immediate = false;
  bool remainder = false;
  const MOp alu = alu_of(instr.op, immediate, remainder);
  if (immediate) {
    if (check != nullptr && check->kind != overlay::Check::None &&
        check->kind != overlay::Check::Overflow &&
        !emit_check_prelude(instr, *check)) {
      return false;
    }
    auto lhs = scalar_of(at(instr, 0));
    auto rhs = scalar_of(at(instr, 1));
    if (!lhs.has_value() || !rhs.has_value()) {
      return false;
    }
    if (remainder) {
      // A remainder divides, multiplies back and subtracts. The
      // MinOverOne prelude above already caught the one divisor whose
      // quotient would overflow.
      push(make_inst(alu, 8, Operand{T2}, *lhs, *rhs));
      push(make_inst(MOp::Mul, 8, Operand{T3}, Operand{T2}, *rhs));
      push(make_inst(MOp::Sub, 8, dst_of(instr), *lhs, Operand{T3}));
      return true;
    }
    push(make_inst(alu, 8, dst_of(instr), *lhs, *rhs));
    if (check != nullptr && check->kind == overlay::Check::Overflow &&
        !emit_overflow_check(instr, *check, *lhs, *rhs)) {
      return false;
    }
    return true;
  }

  if (instr.op == O::Not) {
    auto value = scalar_of(at(instr, 0));
    if (!value.has_value()) {
      return false;
    }
    const ir::TypeTag tag =
        storage_.types()[storage_.registers()[instr.dst].type.idx].tag;
    if (tag == ir::TypeTag::I1) {
      // Logical not of a bool flips its single bit.
      push(make_inst(MOp::Eori, 8, dst_of(instr), *value, Operand{Imm{1}}));
    } else {
      // A bitwise complement of a wider integer: eor against all ones,
      // which the allocator materializes into a scratch register.
      push(make_inst(MOp::Eor, 8, dst_of(instr), *value, Operand{Imm{-1}}));
    }
    return true;
  }

  if (instr.op == O::Eq || instr.op == O::Ne || instr.op == O::Lt ||
      instr.op == O::Le || instr.op == O::Gt || instr.op == O::Ge) {
    auto lhs = scalar_of(at(instr, 0));
    auto rhs = scalar_of(at(instr, 1));
    if (!lhs.has_value() || !rhs.has_value()) {
      return false;
    }
    const ir::TypeTag lhs_tag = storage_.types()[at(instr, 0).type.idx].tag;
    if (is_float_tag(lhs_tag)) {
      const u8 w = lhs_tag == ir::TypeTag::F32 ? 4 : 8;
      constexpr Reg TMP = Reg::X19;  // outside the allocator scratch pool
      if (instr.op == O::Eq || instr.op == O::Ne) {
        // The unordered case sets Z like equality does, so equality
        // needs the overflow flag to separate it; the riscv64 backend's
        // feq answers false there, and this matches it.
        const u32 odd = body_.label_count++;
        const u32 done = body_.label_count++;
        push(make_inst(MOp::Fcmp, w, *lhs, *rhs));
        if (instr.op == O::Eq) {
          MInst to_odd = make_inst(MOp::Bcond, 8, Operand{Label{odd}});
          to_odd.cond = Cond::Vs;
          push(to_odd);
          MInst set = make_inst(MOp::Cset, 8, dst_of(instr));
          set.cond = Cond::Eq;
          push(set);
          push(make_inst(MOp::B, 8, Operand{Label{done}}));
          MInst at_odd = make_inst(MOp::Nop, 8);
          at_odd.label = odd;
          push(at_odd);
          emit_move(dst_of(instr), Operand{ZERO});
          MInst at_done = make_inst(MOp::Nop, 8);
          at_done.label = done;
          push(at_done);
        } else {
          MInst to_odd = make_inst(MOp::Bcond, 8, Operand{Label{odd}});
          to_odd.cond = Cond::Vs;
          push(to_odd);
          MInst set = make_inst(MOp::Cset, 8, Operand{TMP});
          set.cond = Cond::Ne;
          push(set);
          push(make_inst(MOp::B, 8, Operand{Label{done}}));
          MInst at_odd = make_inst(MOp::Nop, 8);
          at_odd.label = odd;
          push(at_odd);
          emit_move(Operand{TMP}, Operand{Imm{1}});
          MInst at_done = make_inst(MOp::Nop, 8);
          at_done.label = done;
          push(at_done);
          emit_move(dst_of(instr), Operand{TMP});
        }
        return true;
      }
      // The ordered inequalities answer false on unordered operands,
      // which is what the riscv64 feq/flt/fle forms answer too.
      Cond set_cond = Cond::Mi;
      bool swap = false;
      switch (instr.op) {
        case O::Lt: set_cond = Cond::Mi; break;
        case O::Le:
          // a <= b ordered is b >= a ordered; the reversed GE reads
          // false on unordered operands, unlike the LE condition.
          set_cond = Cond::Ge;
          swap = true;
          break;
        case O::Gt: set_cond = Cond::Gt; break;
        case O::Ge: set_cond = Cond::Ge; break;
        default: break;
      }
      if (instr.op == O::Le) {
        // a <= b ordered is b >= a ordered; the reversed compare's GE
        // reads false on unordered operands.
        push(make_inst(MOp::Fcmp, w, *rhs, *lhs));
      } else if (swap) {
        push(make_inst(MOp::Fcmp, w, *rhs, *lhs));
      } else {
        push(make_inst(MOp::Fcmp, w, *lhs, *rhs));
      }
      MInst set = make_inst(MOp::Cset, 8, dst_of(instr));
      set.cond = set_cond;
      push(set);
      (void)TMP;
      return true;
    }
    const bool uns = !ir::is_signed_integer_type(lhs_tag);
    const Cond lt = uns ? Cond::Cc : Cond::Lt;
    const Cond ge = uns ? Cond::Cs : Cond::Ge;
    Cond cond = Cond::Eq;
    bool swap = false;
    switch (instr.op) {
      case O::Eq: cond = Cond::Eq; break;
      case O::Ne: cond = Cond::Ne; break;
      case O::Lt: cond = lt; break;
      case O::Le:
        cond = ge;
        swap = true;
        break;
      case O::Gt:
        cond = lt;
        swap = true;
        break;
      case O::Ge: cond = ge; break;
      default: break;
    }
    const u32 yes = body_.label_count++;
    const u32 done = body_.label_count++;
    emit_cmp_branch(swap ? *rhs : *lhs, swap ? *lhs : *rhs, cond, yes);
    emit_move(dst_of(instr), Operand{ZERO});
    push(make_inst(MOp::B, 8, Operand{Label{done}}));
    MInst at_yes = make_inst(MOp::Nop, 8);
    at_yes.label = yes;
    push(at_yes);
    emit_move(dst_of(instr), Operand{Imm{1}});
    MInst at_done = make_inst(MOp::Nop, 8);
    at_done.label = done;
    push(at_done);
    (void)span;
    return true;
  }

  if (instr.op == O::TypeSizeOf || instr.op == O::TypeAlignOf) {
    const ir::TypeLayout layout = storage_.layout_of(instr.measure, width_);
    const u64 value = instr.op == O::TypeSizeOf ? layout.size : layout.align;
    emit_move(dst_of(instr), Operand{Imm{static_cast<i64>(value)}});
    return true;
  }

  if (instr.op == O::Alloca) {
    // The frame slot the vreg names is the storage; no instruction is
    // needed here. Loads and stores through it resolve to the slot.
    const u32 vreg = vreg_of(instr.dst, storage_.registers()[instr.dst].type);
    alloca_storage_.insert(vreg);
    pointee_of_vreg_.insert_or_assign(vreg,
                                      storage_.registers()[instr.dst].type);
    return true;
  }

  if (instr.op == O::Load) {
    if (!at(instr, 0).is<ir::RegisterIdx>()) {
      return false;
    }
    const u64 size =
        storage_.layout_of(storage_.registers()[instr.dst].type, width_).size;
    if (size == 0) {
      // A zero-sized value has no storage; reading it is a no-op.
      return true;
    }
    if (size > 8) {
      const u32 dst_vreg =
          vreg_of(instr.dst, storage_.registers()[instr.dst].type);
      // The whole aggregate now lives in this vreg's slot; mark it so
      // projections and place_of read the slot instead of treating the
      // first word as a pointer to the value.
      alloca_storage_.insert(dst_vreg);
      emit_copy(Operand{SlotRef{dst_vreg, 0}}, place_of(at(instr, 0)), size);
      return true;
    }
    const u8 w = static_cast<u8>(size);
    const ir::TypeTag loaded_tag =
        storage_.types()[storage_.registers()[instr.dst].type.idx].tag;
    if (is_float_tag(loaded_tag)) {
      push(make_inst(MOp::LdrF, w, dst_of(instr), place_of(at(instr, 0))));
      return true;
    }
    const MOp load = load_of(w, loaded_tag);
    push(make_inst(load, load_width(load, w), dst_of(instr),
                   place_of(at(instr, 0))));
    return true;
  }

  if (instr.op == O::Store) {
    // IR order is [value, ptr].
    const ir::Operand& value_op = at(instr, 0);
    if (!at(instr, 1).is<ir::RegisterIdx>()) {
      return false;
    }
    // A string literal is two words: the address of its bytes and the
    // byte count. Store both into the destination slot.
    if (value_op.is<ir::ImmutableIdx>() &&
        storage_.types()[value_op.type.idx].tag == ir::TypeTag::Str) {
      const ir::Immutable& imm = storage_.immutables()[value_op.as_immutable()];
      const std::string_view text = strings_.get(imm.data.str_id_value);
      const SymbolRef symbol = string_ref(rodata_.name(rodata_.intern(text)));
      const Operand dst = place_of(at(instr, 1));
      // The allocator cannot materialize a SymbolRef as a store value;
      // materialize the literal's address into a scratch register first.
      constexpr Reg SCRATCH = Reg::X19;
      push(make_inst(MOp::LoadAddr, 8, Operand{SCRATCH}, Operand{symbol}));
      emit_store_addr(dst, 0, Operand{SCRATCH});
      emit_store_addr(dst, 8, Operand{Imm{static_cast<i64>(text.size())}});
      return true;
    }
    if (storage_.layout_of(value_op.type, width_).size == 0) {
      return true;
    }
    if (value_op.is<ir::FunctionIdx>()) {
      const SymbolRef sym =
          string_ref(".Lfn." + std::to_string(value_op.as_function().idx));
      constexpr Reg SCRATCH = Reg::X19;
      push(make_inst(MOp::LoadAddr, 8, Operand{SCRATCH}, Operand{sym}));
      push(make_inst(MOp::Str, 8, Operand{SCRATCH}, place_of(at(instr, 1))));
      return true;
    }
    const u64 store_size = storage_.layout_of(value_op.type, width_).size;
    if (store_size > 8 && value_op.is<ir::RegisterIdx>()) {
      const u32 src = vreg_of(value_op.as_register(), value_op.type);
      emit_copy(place_of(at(instr, 1)), Operand{SlotRef{src, 0}}, store_size);
      return true;
    }
    auto value = scalar_of(value_op);
    if (!value.has_value()) {
      return false;
    }
    u8 w = store_width(value_op);
    if (w > 4 && w < 8) {
      w = 8;
    }
    const ir::TypeTag value_tag = storage_.types()[value_op.type.idx].tag;
    if (is_float_tag(value_tag)) {
      push(make_inst(MOp::StrF, w, *value, place_of(at(instr, 1))));
      return true;
    }
    push(make_inst(store_of(w), w, *value, place_of(at(instr, 1))));
    return true;
  }

  if (instr.op == O::ExtractValue) {
    if (at(instr, 0).is<ir::ImmutableIdx>() &&
        storage_.types()[at(instr, 0).type.idx].tag == ir::TypeTag::Str) {
      if (!at(instr, 1).is<ir::ImmutableIdx>()) {
        return false;
      }
      const ir::Immutable& imm =
          storage_.immutables()[at(instr, 0).as_immutable()];
      const std::string_view text = strings_.get(imm.data.str_id_value);
      const ir::Immutable& idx =
          storage_.immutables()[at(instr, 1).as_immutable()];
      const u64 which = idx.as_u64_integer(storage_.types()[idx.type.idx].tag);
      if (which == 0) {
        const SymbolRef symbol = string_ref(rodata_.name(rodata_.intern(text)));
        push(make_inst(MOp::LoadAddr, 8, dst_of(instr), Operand{symbol}));
      } else {
        emit_move(dst_of(instr), Operand{Imm{static_cast<i64>(text.size())}});
      }
      return true;
    }
    if (!at(instr, 0).is<ir::RegisterIdx>()) {
      return false;
    }
    const ir::TypeIdx aggregate_type = at(instr, 0).type;
    const ir::TypeTag tag = storage_.types()[aggregate_type.idx].tag;
    if (!at(instr, 1).is<ir::ImmutableIdx>()) {
      return false;
    }
    const ir::Immutable& index_imm =
        storage_.immutables()[at(instr, 1).as_immutable()];
    const u64 which =
        index_imm.as_u64_integer(storage_.types()[index_imm.type.idx].tag);
    i64 offset = 0;
    if (tag == ir::TypeTag::Struct || tag == ir::TypeTag::Tuple) {
      const ir::TypeIdxRange fields =
          tag == ir::TypeTag::Struct
              ? storage_
                    .struct_types()[storage_.types()[aggregate_type.idx]
                                        .as_struct()]
                    .fields
              : storage_
                    .tuple_types()[storage_.types()[aggregate_type.idx]
                                       .as_tuple()]
                    .elements;
      const auto hints =
          tag == ir::TypeTag::Struct
              ? ir::field_hints_of(
                    storage_.state(),
                    storage_.struct_types()[storage_.types()[aggregate_type.idx]
                                                .as_struct()])
              : std::pair<const ir::TypeLayoutHints*, u32>{nullptr, 0};
      offset = static_cast<i64>(
          ir::field_offset(storage_.state(), fields, static_cast<u32>(which),
                           width_, hints.first, hints.second));
    } else if (tag == ir::TypeTag::Str) {
      offset = static_cast<i64>(which * 8);
    } else {
      // A two-word pair carried in one slot: each word at 8 bytes.
      offset = static_cast<i64>(which * 8);
    }
    const u32 base_vreg = vreg_of(at(instr, 0).as_register(), aggregate_type);
    if (alloca_storage_.contains(base_vreg)) {
      push(make_inst(MOp::Ldr, 8, dst_of(instr),
                     Operand{SlotRef{base_vreg, static_cast<i32>(offset)}}));
    } else {
      push(make_inst(MOp::Ldr, 8, dst_of(instr),
                     Operand{make_mem(RegRef{VReg{base_vreg}},
                                      static_cast<i32>(offset))}));
    }
    return true;
  }

  if (instr.op == O::EnumTagSet || instr.op == O::EnumTagLoad ||
      instr.op == O::EnumFieldAddr) {
    if (!at(instr, 0).is<ir::RegisterIdx>()) {
      return false;
    }
    const ir::TypeIdx enum_type =
        ir::enum_place_type(storage_.state(), at(instr, 0).type);
    const ir::EnumNiche niche = ir::enum_niche(storage_.state(), enum_type);
    const u32 base_vreg =
        vreg_of(at(instr, 0).as_register(), at(instr, 0).type);
    const Operand place = place_of(at(instr, 0));
    if (ir::enum_is_zst(storage_.state(), enum_type)) {
      if (instr.op == O::EnumTagLoad) {
        emit_move(dst_of(instr), Operand{ZERO});
      }
      return true;
    }
    if (instr.op == O::EnumTagSet) {
      auto tag = scalar_of(at(instr, 1));
      if (!tag.has_value()) {
        return false;
      }
      if (!niche.has) {
        const u8 tag_width = ir::enum_tag_width(storage_.state(), enum_type);
        push(make_inst(store_of(tag_width), tag_width, *tag, place));
        return true;
      }
      const u8 width = static_cast<u8>(
          std::min<u64>(storage_.layout_of(niche.slot, width_).size, 8));
      const i64 spell =
          niche.slot == niche.payload ? 0 : static_cast<i64>(niche.sentinel);
      const u32 carrying = body_.label_count++;
      const u32 done = body_.label_count++;
      emit_move(Operand{T1}, Operand{Imm{static_cast<i64>(niche.fieldless)}});
      emit_cmp_branch(*tag, Operand{T1}, Cond::Ne, carrying);
      push(make_inst(store_of(width), width, Operand{Imm{spell}}, place));
      push(make_inst(MOp::B, 8, Operand{Label{done}}));
      MInst at_carrying = make_inst(MOp::Nop, 8);
      at_carrying.label = carrying;
      push(at_carrying);
      push(make_inst(store_of(width), width, Operand{ZERO}, place));
      MInst at_done = make_inst(MOp::Nop, 8);
      at_done.label = done;
      push(at_done);
      return true;
    }
    if (instr.op == O::EnumTagLoad) {
      if (!niche.has) {
        const u8 tag_width = ir::enum_tag_width(storage_.state(), enum_type);
        const MOp load = load_of(tag_width);
        push(
            make_inst(load, load_width(load, tag_width), dst_of(instr), place));
        return true;
      }
      const u8 width = static_cast<u8>(
          std::min<u64>(storage_.layout_of(niche.slot, width_).size, 8));
      const u32 yes = body_.label_count++;
      const u32 done = body_.label_count++;
      const MOp load = load_of(width);
      push(make_inst(load, load_width(load, width), Operand{T0}, place));
      if (niche.slot == niche.payload) {
        push(make_inst(MOp::Cbz, 8, Operand{T0}, Operand{Label{yes}}));
      } else {
        emit_move(Operand{T1}, Operand{Imm{static_cast<i64>(niche.sentinel)}});
        emit_cmp_branch(Operand{T0}, Operand{T1}, Cond::Cs, yes);
      }
      emit_move(dst_of(instr), Operand{Imm{static_cast<i64>(niche.carrying)}});
      push(make_inst(MOp::B, 8, Operand{Label{done}}));
      MInst at_yes = make_inst(MOp::Nop, 8);
      at_yes.label = yes;
      push(at_yes);
      emit_move(dst_of(instr), Operand{Imm{static_cast<i64>(niche.fieldless)}});
      MInst at_done = make_inst(MOp::Nop, 8);
      at_done.label = done;
      push(at_done);
      return true;
    }
    i64 offset = 0;
    if (!niche.has && instr.operands.size() == 3) {
      const ir::Immutable& variant_imm =
          storage_.immutables()[at(instr, 1).as_immutable()];
      const u64 variant = variant_imm.as_u64_integer(
          storage_.types()[variant_imm.type.idx].tag);
      const ir::Immutable& field_imm =
          storage_.immutables()[at(instr, 2).as_immutable()];
      const u64 field =
          field_imm.as_u64_integer(storage_.types()[field_imm.type.idx].tag);
      const ir::EnumType& shape =
          storage_.enum_types()[storage_.types()[enum_type.idx].as_enum()];
      const ir::TypeIdxRange fields =
          storage_.enum_variant_types()[shape.variants[variant]].fields;
      const ir::TypeLayout area =
          ir::enum_payload_area(storage_.state(), enum_type, width_);
      const u64 disc = ir::enum_tag_width(storage_.state(), enum_type);
      const u64 payload_start =
          area.align <= 1 ? disc
                          : (disc + area.align - 1) / area.align * area.align;
      offset = static_cast<i64>(
          payload_start + ir::field_offset(storage_.state(), fields,
                                           static_cast<u32>(field), width_));
    }
    const u32 addr_vreg =
        vreg_of(instr.dst, storage_.registers()[instr.dst].type);
    // The result names a field but holds its address.
    body_.vreg_sizes[addr_vreg] = std::max<u32>(body_.vreg_sizes[addr_vreg], 8);
    pointee_of_vreg_.insert_or_assign(addr_vreg,
                                      niche.has ? niche.payload : enum_type);
    if (alloca_storage_.contains(base_vreg)) {
      push(make_inst(MOp::Addr, 8, dst_of(instr),
                     Operand{SlotRef{base_vreg, static_cast<i32>(offset)}}));
    } else {
      push(make_inst(MOp::Addi, 8, dst_of(instr), Operand{VReg{base_vreg}},
                     Operand{Imm{offset}}));
    }
    return true;
  }

  if (instr.op == O::FAdd || instr.op == O::FSub || instr.op == O::FMul ||
      instr.op == O::FDiv) {
    if (!instr.dst.is_valid() || instr.operands.size() != 2) {
      return false;
    }
    const ir::TypeTag tag =
        storage_.types()[storage_.registers()[instr.dst].type.idx].tag;
    const u8 w = (tag == ir::TypeTag::F32) ? 4 : 8;
    auto lhs = scalar_of(at(instr, 0));
    auto rhs = scalar_of(at(instr, 1));
    if (!lhs.has_value() || !rhs.has_value()) {
      return false;
    }
    const MOp op = instr.op == O::FAdd   ? MOp::Fadd
                   : instr.op == O::FSub ? MOp::Fsub
                   : instr.op == O::FMul ? MOp::Fmul
                                         : MOp::Fdiv;
    push(make_inst(op, w, dst_of(instr), *lhs, *rhs));
    return true;
  }

  if (instr.op == O::FNeg) {
    if (!instr.dst.is_valid()) {
      return false;
    }
    auto value = scalar_of(at(instr, 0));
    if (!value.has_value()) {
      return false;
    }
    const ir::TypeTag tag =
        storage_.types()[storage_.registers()[instr.dst].type.idx].tag;
    const u8 w = (tag == ir::TypeTag::F32) ? 4 : 8;
    push(make_inst(MOp::Fneg, w, dst_of(instr), *value));
    return true;
  }

  if (instr.op == O::TypeCast) {
    auto value = scalar_of(at(instr, 0));
    if (!value.has_value()) {
      return false;
    }
    const ir::TypeTag src_tag = storage_.types()[at(instr, 0).type.idx].tag;
    const ir::TypeTag dst_tag =
        storage_.types()[storage_.registers()[instr.dst].type.idx].tag;
    const bool src_float =
        src_tag == ir::TypeTag::F32 || src_tag == ir::TypeTag::F64;
    const bool dst_float =
        dst_tag == ir::TypeTag::F32 || dst_tag == ir::TypeTag::F64;
    if (src_float && !dst_float) {
      // A float-to-integer cast saturates to the destination's range and
      // maps NaN to zero. Convert to a 64-bit integer first, then clamp.
      return emit_float_to_int_cast(instr, *value, src_tag, dst_tag);
    }
    if (src_float && dst_float && src_tag != dst_tag) {
      // Widen or narrow between f32 and f64.
      const FcvtMode mode =
          src_tag == ir::TypeTag::F64 ? FcvtMode::F64ToF32 : FcvtMode::F32ToF64;
      push(make_inst(MOp::Fcvt, dst_tag == ir::TypeTag::F32 ? 4 : 8,
                     dst_of(instr), *value, Operand{mode}));
      return true;
    }
    if (!src_float && dst_float) {
      // Integer -> float: pick signed/unsigned and source width.
      const bool uns = ir::is_unsigned_integer_type(src_tag);
      const u64 bits = storage_.layout_of(at(instr, 0).type, width_).size * 8;
      const bool wide = bits > 32;
      const FcvtMode mode =
          dst_tag == ir::TypeTag::F32
              ? (uns ? (wide ? FcvtMode::U64ToF32 : FcvtMode::U32ToF32)
                     : (wide ? FcvtMode::I64ToF32 : FcvtMode::I32ToF32))
              : (uns ? (wide ? FcvtMode::U64ToF64 : FcvtMode::U32ToF64)
                     : (wide ? FcvtMode::I64ToF64 : FcvtMode::I32ToF64));
      const u8 w = dst_tag == ir::TypeTag::F32 ? 4 : 8;
      constexpr Reg INTEGER = Reg::X19;
      emit_move(Operand{INTEGER}, *value);
      push(make_inst(MOp::Fcvt, w, dst_of(instr), Operand{INTEGER},
                     Operand{mode}));
      return true;
    }
    // Pointers and integers of the same width are the same bits; narrow
    // sources are already zero/sign-extended into their slot by the
    // store that placed them there.
    emit_move(dst_of(instr), *value);
    return true;
  }

  if (instr.op == O::GetElementPtr) {
    if (!at(instr, 0).is<ir::RegisterIdx>()) {
      return false;
    }
    const u32 base_vreg =
        vreg_of(at(instr, 0).as_register(), at(instr, 0).type);
    ir::TypeIdx type =
        pointee_of_vreg_.contains(base_vreg)
            ? pointee_of_vreg_.at(base_vreg)
            : storage_.registers()[at(instr, 0).as_register()].type;
    const u32 count = instr.operands.size();
    const bool dynamic =
        count > 2 && at(instr, count - 1).is<ir::RegisterIdx>();
    const i64 offset =
        projection_offset(instr, dynamic ? count - 1 : count, type);
    const u32 addr_vreg =
        vreg_of(instr.dst, storage_.registers()[instr.dst].type);
    // The register names an element, but holds its address: keep the
    // element's type yet give the slot a full pointer's width.
    body_.vreg_sizes[addr_vreg] = std::max<u32>(body_.vreg_sizes[addr_vreg], 8);
    const Operand addr = Operand{VReg{addr_vreg}};
    if (alloca_storage_.contains(base_vreg)) {
      push(make_inst(MOp::Addr, 8, addr,
                     Operand{SlotRef{base_vreg, static_cast<i32>(offset)}}));
    } else {
      // The allocator resolves the base vreg into a scratch register.
      push(make_inst(MOp::Addi, 8, addr, Operand{VReg{base_vreg}},
                     Operand{Imm{offset}}));
    }
    if (dynamic) {
      // A register index scales by the element size; projection_offset
      // cannot encode it as a byte displacement.
      u64 stride = 1;
      const ir::TypeTag tag = storage_.types()[type.idx].tag;
      if (tag == ir::TypeTag::Array) {
        const ir::ArrayType& array =
            storage_.array_types()[storage_.types()[type.idx].as_array()];
        stride = storage_.layout_of(array.element, width_).size;
        type = array.element;
      } else if (passage_of(type) == Passage::TwoWord) {
        stride = 8;
      } else {
        stride = storage_.layout_of(type, width_).size;
      }
      auto index = scalar_of(at(instr, count - 1));
      if (!index.has_value()) {
        return false;
      }
      constexpr Reg SCALED = Reg::X19;
      constexpr Reg RESULT = Reg::X20;
      emit_move(Operand{SCALED}, *index);
      push(make_inst(MOp::Movz, 8, Operand{RESULT},
                     Operand{Imm{static_cast<i64>(stride)}}, Operand{Imm{0}}));
      push(make_inst(MOp::Mul, 8, Operand{RESULT}, Operand{SCALED},
                     Operand{RESULT}));
      push(make_inst(MOp::Add, 8, addr, addr, Operand{RESULT}));
    }
    pointee_of_vreg_.insert_or_assign(addr_vreg, type);
    return true;
  }

  if (instr.op == O::Select) {
    // operands = [cond, true_val, false_val].
    if (instr.operands.size() != 3) {
      return false;
    }
    auto cond = scalar_of(at(instr, 0));
    auto yes = scalar_of(at(instr, 1));
    auto no = scalar_of(at(instr, 2));
    if (!cond.has_value() || !yes.has_value() || !no.has_value()) {
      return false;
    }
    const u32 taken = body_.label_count++;
    const u32 done = body_.label_count++;
    MInst branch = make_inst(MOp::Cbnz, 8, *cond, Operand{Label{taken}});
    push(branch);
    emit_move(dst_of(instr), *no);
    push(make_inst(MOp::B, 8, Operand{Label{done}}));
    MInst at_taken = make_inst(MOp::Nop, 8);
    at_taken.label = taken;
    push(at_taken);
    emit_move(dst_of(instr), *yes);
    MInst at_done = make_inst(MOp::Nop, 8);
    at_done.label = done;
    push(at_done);
    return true;
  }

  if (instr.op == O::Memcopy) {
    // operands = [dst, src, len]. Copy bytes with a loop.
    auto dst = scalar_of(at(instr, 0));
    auto src = scalar_of(at(instr, 1));
    auto len = scalar_of(at(instr, 2));
    if (!dst.has_value() || !src.has_value() || !len.has_value()) {
      return false;
    }
    // The loop counters live across instructions, so they must avoid
    // the allocator's per-instruction scratch pool.
    constexpr Reg DST_REG = Reg::X19;
    constexpr Reg SRC_REG = Reg::X20;
    constexpr Reg LEN_REG = Reg::X23;
    emit_pointer_into(at(instr, 0), *dst, DST_REG);
    emit_pointer_into(at(instr, 1), *src, SRC_REG);
    emit_move(Operand{LEN_REG}, *len);
    const u32 loop = body_.label_count++;
    const u32 done = body_.label_count++;
    MInst at_loop = make_inst(MOp::Nop, 8);
    at_loop.label = loop;
    push(at_loop);
    push(make_inst(MOp::Cbz, 8, Operand{LEN_REG}, Operand{Label{done}}));
    push(make_inst(MOp::Ldrb, 1, Operand{A0},
                   Operand{make_mem(RegRef{SRC_REG}, 0)}));
    push(make_inst(MOp::Strb, 1, Operand{A0},
                   Operand{make_mem(RegRef{DST_REG}, 0)}));
    push(make_inst(MOp::Addi, 8, Operand{DST_REG}, Operand{DST_REG},
                   Operand{Imm{1}}));
    push(make_inst(MOp::Addi, 8, Operand{SRC_REG}, Operand{SRC_REG},
                   Operand{Imm{1}}));
    push(make_inst(MOp::Subi, 8, Operand{LEN_REG}, Operand{LEN_REG},
                   Operand{Imm{1}}));
    push(make_inst(MOp::B, 8, Operand{Label{loop}}));
    MInst at_done = make_inst(MOp::Nop, 8);
    at_done.label = done;
    push(at_done);
    return true;
  }

  if (instr.op == O::Memset) {
    // operands = [dst, value, len]. Fill bytes with a simple loop:
    //   x12=cursor, x13=remaining, x14=value.
    auto dst = scalar_of(at(instr, 0));
    auto value = scalar_of(at(instr, 1));
    auto len = scalar_of(at(instr, 2));
    if (!dst.has_value() || !value.has_value() || !len.has_value()) {
      return false;
    }
    // Loop state lives across instructions, so keep it outside the
    // allocator's scratch pool; a large length immediate is materialized
    // into pool[0] and would clobber the cursor otherwise.
    constexpr Reg CURSOR = Reg::X19;
    constexpr Reg REMAINING = Reg::X20;
    constexpr Reg BYTE_VALUE = Reg::X23;
    emit_pointer_into(at(instr, 0), *dst, CURSOR);
    emit_move(Operand{REMAINING}, *len);
    emit_move(Operand{BYTE_VALUE}, *value);
    const u32 loop = body_.label_count++;
    const u32 done = body_.label_count++;
    MInst at_loop = make_inst(MOp::Nop, 8);
    at_loop.label = loop;
    push(at_loop);
    push(make_inst(MOp::Cbz, 8, Operand{REMAINING}, Operand{Label{done}}));
    push(make_inst(MOp::Strb, 1, Operand{BYTE_VALUE},
                   Operand{make_mem(RegRef{CURSOR}, 0)}));
    push(make_inst(MOp::Addi, 8, Operand{CURSOR}, Operand{CURSOR},
                   Operand{Imm{1}}));
    push(make_inst(MOp::Subi, 8, Operand{REMAINING}, Operand{REMAINING},
                   Operand{Imm{1}}));
    push(make_inst(MOp::B, 8, Operand{Label{loop}}));
    MInst at_done = make_inst(MOp::Nop, 8);
    at_done.label = done;
    push(at_done);
    return true;
  }

  if (instr.op == O::ElemOffset) {
    // operands = [base_ptr, index]; the destination's type names the
    // element, so the byte stride comes from its pointee.
    if (!at(instr, 0).is<ir::RegisterIdx>() || instr.operands.size() != 2) {
      return false;
    }
    const ir::TypeIdx dst_type = storage_.registers()[instr.dst].type;
    const ir::TypeTag dst_tag = storage_.types()[dst_type.idx].tag;
    ir::TypeIdx element = dst_type;
    if (dst_tag == ir::TypeTag::Ref || dst_tag == ir::TypeTag::MutRef ||
        dst_tag == ir::TypeTag::Ptr || dst_tag == ir::TypeTag::RawPtr ||
        dst_tag == ir::TypeTag::RawMutPtr) {
      element =
          storage_.ref_types()[storage_.types()[dst_type.idx].as_ref()].pointee;
    }
    const u64 stride = storage_.layout_of(element, width_).size;
    auto index = scalar_of(at(instr, 1));
    if (!index.has_value()) {
      return false;
    }
    const u32 base_vreg =
        vreg_of(at(instr, 0).as_register(), at(instr, 0).type);
    const u32 addr_vreg = vreg_of(instr.dst, dst_type);
    // The destination names the element reached but holds its address;
    // keep the type yet give the slot a full pointer's width.
    body_.vreg_sizes[addr_vreg] = std::max<u32>(body_.vreg_sizes[addr_vreg], 8);
    if (const Imm* imm = std::get_if<Imm>(&*index); imm != nullptr) {
      const i64 disp = imm->value * static_cast<i64>(stride);
      if (alloca_storage_.contains(base_vreg)) {
        push(make_inst(MOp::Addr, 8, dst_of(instr),
                       Operand{SlotRef{base_vreg, static_cast<i32>(disp)}}));
      } else {
        push(make_inst(MOp::Addi, 8, dst_of(instr), Operand{VReg{base_vreg}},
                       Operand{Imm{disp}}));
      }
    } else {
      // A register index: materialize the stride into a scratch, scale
      // the index, then add it to the base.
      // Use scratch registers outside the allocator pool: the final
      // Add's destination vreg is materialized into pool[0], which
      // would clobber the scaled index held there.
      constexpr Reg IDX = Reg::X19;
      constexpr Reg SCALED = Reg::X20;
      emit_move(Operand{IDX}, *index);
      push(make_inst(MOp::Movz, 8, Operand{SCALED},
                     Operand{Imm{static_cast<i64>(stride)}}, Operand{Imm{0}}));
      push(make_inst(MOp::Mul, 8, Operand{SCALED}, Operand{IDX},
                     Operand{SCALED}));
      // An `alloca` base names its slot as storage, so the address is
      // materialized before the scaled index rides on it.
      if (alloca_storage_.contains(base_vreg)) {
        push(make_inst(MOp::Addr, 8, dst_of(instr),
                       Operand{SlotRef{base_vreg, 0}}));
        push(make_inst(MOp::Add, 8, dst_of(instr),
                       Operand{VReg{vreg_of(instr.dst, dst_type)}},
                       Operand{SCALED}));
      } else {
        push(make_inst(MOp::Add, 8, dst_of(instr), Operand{VReg{base_vreg}},
                       Operand{SCALED}));
      }
    }
    pointee_of_vreg_.insert_or_assign(vreg_of(instr.dst, dst_type), element);
    return true;
  }

  if (instr.op == O::Call) {
    return emit_call(instr, span);
  }
  if (instr.op == O::InlineAsm) {
    return emit_asm(instr, span);
  }

  if (instr.op == O::FunctionPointer) {
    const ir::Operand& callee = at(instr, 0);
    std::string symbol;
    if (callee.is<ir::FunctionIdx>()) {
      symbol = ".Lfn." + std::to_string(callee.as_function().idx);
    } else if (callee.is<ir::ExternalFunctionIdx>()) {
      symbol = std::string(strings_.get(
          storage_.external_functions()[callee.as_external_function()]
              .meta.name));
    } else {
      return unsupported(span, "a function reference with no symbol");
    }
    const ir::TypeIdx dst_type = storage_.registers()[instr.dst].type;
    const bool c_convention =
        storage_.types()[dst_type.idx].tag == ir::TypeTag::Function ||
        storage_.func_types()[storage_.types()[dst_type.idx].as_func()]
                .convention == ir::CallingConvention::C;
    const u32 vreg = vreg_of(instr.dst, dst_type);
    const SymbolRef symbol_id = string_ref(symbol);
    constexpr Reg SCRATCH = Reg::X19;
    push(make_inst(MOp::LoadAddr, 8, Operand{SCRATCH}, Operand{symbol_id}));
    push(make_inst(MOp::Str, 8, Operand{SCRATCH}, Operand{SlotRef{vreg, 0}}));
    if (storage_.types()[dst_type.idx].tag == ir::TypeTag::Func &&
        !c_convention) {
      push(make_inst(MOp::Str, 8, Operand{ZERO}, Operand{SlotRef{vreg, 8}}));
    }
    return true;
  }

  return unsupported(span, ir::opcode_to_str(instr.op));
}

void Selector::emit_asm_imm(const Reg dst, const i64 value) {
  std::vector<MInst> seq;
  emit_materialize(seq, dst, value);
  for (MInst& inst : seq) {
    push(inst);
  }
}

bool Selector::emit_asm(const ir::Instruction& instr, const diag::Span span) {
  const ir::InlineAsmIdx index = at(instr, 0).as_inline_asm();
  const ir::InlineAsm& asm_row = storage_.inline_asms()[index.idx];
  const std::string templ(strings_.get(asm_row.templ));

  // A clobber the template names: a register bit for the frame scan, or no
  // register at all for "memory".
  u64 clobber_mask = 0;
  for (u32 i = 0; i < asm_row.clobbers.size(); ++i) {
    const std::string_view name = strings_.get(
        storage_.inline_asm_clobbers()[asm_row.clobbers.head() + i].name);
    if (name == "memory") {
      continue;
    }
    const Reg* reg = asm_register(name);
    if (reg == nullptr) {
      (void)unsupported(span,
                        "an inline asm clobber the backend does not know");
      return false;
    }
    clobber_mask |= 1ull << static_cast<u8>(*reg);
  }

  const auto load_op = [](const u8 width, const bool sign_extend) -> MOp {
    switch (width) {
      case 1: return sign_extend ? MOp::Ldrsb : MOp::Ldrb;
      case 2: return sign_extend ? MOp::Ldrsh : MOp::Ldrh;
      case 4: return sign_extend ? MOp::Ldrsw : MOp::Ldr;
      default: return MOp::Ldr;
    }
  };
  const auto load_width_of = [](const MOp op, const u8 narrow) {
    switch (op) {
      case MOp::Ldrsb:
      case MOp::Ldrsh:
      case MOp::Ldrsw: return u8{8};
      default: return narrow;
    }
  };
  const auto store_op = [](const u8 width) -> MOp {
    switch (width) {
      case 1: return MOp::Strb;
      case 2: return MOp::Strh;
      case 4: return MOp::Str;
      default: return MOp::Str;
    }
  };
  const auto int_width = [](const ir::TypeTag tag) -> u8 {
    switch (tag) {
      case ir::TypeTag::I8:
      case ir::TypeTag::U8:
      case ir::TypeTag::Char:
      case ir::TypeTag::I1: return 1;
      case ir::TypeTag::I16:
      case ir::TypeTag::U16: return 2;
      case ir::TypeTag::I32:
      case ir::TypeTag::U32:
      case ir::TypeTag::Rune: return 4;
      default: return 8;
    }
  };

  // Operand setup: in and in-out values move into their named registers,
  // out has none. The value operands ride in operand order after the
  // descriptor.
  u32 value_index = 1;
  std::optional<Reg> out_reg;
  for (u32 i = 0; i < asm_row.operands.size(); ++i) {
    const ir::InlineAsmOperand& operand =
        storage_.inline_asm_operands()[asm_row.operands.head() + i];
    const std::string_view name(strings_.get(operand.reg));
    const Reg* reg = asm_register(name);
    if (reg == nullptr) {
      const std::string what =
          "the inline asm register '" + std::string(name) + "'";
      (void)unsupported(span, what);
      return false;
    }
    if (operand.kind == ir::InlineAsmOperandKind::Out) {
      out_reg = *reg;
      continue;
    }
    const ir::Operand& value = at(instr, value_index++);
    if (value.is<ir::ImmutableIdx>()) {
      const ir::Immutable& imm = storage_.immutables()[value.as_immutable()];
      const ir::TypeTag tag = storage_.types()[imm.type.idx].tag;
      if (!is_integer_tag(tag)) {
        (void)unsupported(
            span, "an inline asm operand that is not an integer literal");
        return false;
      }
      emit_asm_imm(*reg, static_cast<i64>(imm.as_u64_integer(tag)));
    } else if (value.is<ir::RegisterIdx>()) {
      const ir::TypeTag tag = storage_.types()[value.type.idx].tag;
      const u8 width = int_width(tag);
      const bool sgn = is_signed_integer_tag(tag);
      const u32 vreg = vreg_of(value.as_register(), value.type);
      const MOp op = load_op(width, sgn);
      push(make_inst(op, load_width_of(op, width), Operand{*reg},
                     Operand{SlotRef{vreg, 0}}));
    } else {
      (void)unsupported(span,
                        "an inline asm operand the backend cannot materialize");
      return false;
    }
    if (operand.kind == ir::InlineAsmOperandKind::InOut) {
      out_reg = *reg;
    }
  }

  // The template, decoded. Anything outside the whitelist is refused; the
  // general case belongs to the LLVM backend.
  const std::vector<std::string_view> lines = asm_lines(templ);
  if (lines.empty()) {
    MInst noop = make_inst(MOp::Nop, 8);
    noop.extra_def = clobber_mask;
    push(noop);
  } else {
    for (const std::string_view line : lines) {
      const std::optional<MOp> op = asm_op_of(line);
      if (!op.has_value()) {
        const std::string what = "the inline asm instruction '" +
                                 std::string(line) +
                                 "' is not supported by the direct backend";
        (void)unsupported(span, what);
        return false;
      }
      MInst decoded = make_inst(*op, 8);
      decoded.extra_def = clobber_mask;
      push(decoded);
    }
  }

  if (instr.dst.is_valid()) {
    if (!out_reg.has_value()) {
      (void)unsupported(span, "an inline asm with no output register");
      return false;
    }
    // The value comes back at the slot's natural width.
    const u32 vreg = vreg_of(instr.dst, storage_.registers()[instr.dst].type);
    const ir::TypeTag tag =
        storage_.types()[storage_.registers()[instr.dst].type.idx].tag;
    const u8 width = int_width(tag);
    push(make_inst(store_op(width), width, Operand{*out_reg},
                   Operand{SlotRef{vreg, 0}}));
  }
  return true;
}

bool Selector::emit_call(const ir::Instruction& instr, const diag::Span span) {
  u32 next_arg = 0;
  u32 next_float = 0;
  u32 stack_offset = 0;
  // A value that did not fit a register is written into the frame's
  // outgoing area; the callee reads it at [fp+16+offset].
  const auto spill = [&](const Operand& value) {
    push(make_inst(
        MOp::Str, 8, value,
        Operand{make_mem(RegRef{SP}, static_cast<i32>(stack_offset))}));
    stack_offset += 8;
    body_.outgoing = std::max(body_.outgoing, stack_offset);
  };
  const auto spill_float = [&](const Operand& value, const u8 width) {
    push(make_inst(
        MOp::StrF, width, value,
        Operand{make_mem(RegRef{SP}, static_cast<i32>(stack_offset))}));
    stack_offset += 8;
    body_.outgoing = std::max(body_.outgoing, stack_offset);
  };
  const bool aggregate_result =
      instr.dst.is_valid() &&
      passage_of(storage_.registers()[instr.dst].type) == Passage::ByAddress;
  if (aggregate_result) {
    // The indirect-result pointer rides x8, beside the argument
    // registers; the user arguments still start at x0.
    const u32 vreg = vreg_of(instr.dst, storage_.registers()[instr.dst].type);
    alloca_storage_.insert(vreg);
    push(make_inst(MOp::Addr, 8, Operand{SRET_REG}, Operand{SlotRef{vreg, 0}}));
  }
  const ir::Operand& callee_op = at(instr, 0);
  const bool indirect = callee_op.is<ir::RegisterIdx>();
  bool c_convention = false;
  if (indirect) {
    const ir::TypeNode& callee_node = storage_.types()[callee_op.type.idx];
    c_convention = callee_node.tag == ir::TypeTag::Func &&
                   storage_.func_types()[callee_node.as_func()].convention ==
                       ir::CallingConvention::C;
  }
  u32 closure_vreg = 0;
  if (indirect) {
    closure_vreg = vreg_of(callee_op.as_register(), callee_op.type);
    if (!c_convention) {
      push(make_inst(MOp::Ldr, 8, Operand{ARG_REGS[next_arg++]},
                     Operand{SlotRef{closure_vreg, 8}}));
    }
  }
  for (u32 at_index = 1; at_index < instr.operands.size(); ++at_index) {
    const ir::Operand& arg = at(instr, at_index);
    const ir::TypeTag tag = storage_.types()[arg.type.idx].tag;
    if (is_float_tag(tag)) {
      const u8 w = tag == ir::TypeTag::F32 ? 4 : 8;
      if (next_float >= ARG_FREG_COUNT) {
        auto side = arg.is<ir::RegisterIdx>()
                        ? std::optional<Operand>{Operand{
                              SlotRef{vreg_of(arg.as_register(), arg.type), 0}}}
                        : scalar_of(arg);
        if (!side.has_value()) {
          return unsupported(span,
                             "a floating-point call argument with no lowering");
        }
        spill_float(*side, w);
        continue;
      }
      const u32 vreg =
          arg.is<ir::RegisterIdx>() ? vreg_of(arg.as_register(), arg.type) : 0;
      if (arg.is<ir::RegisterIdx>()) {
        push(make_inst(MOp::LdrF, w, Operand{ARG_FREGS[next_float++]},
                       Operand{SlotRef{vreg, 0}}));
      } else {
        auto side = scalar_of(arg);
        if (!side.has_value()) {
          return unsupported(span,
                             "a floating-point call argument with no lowering");
        }
        push(make_inst(MOp::FmovReg, w, Operand{ARG_FREGS[next_float++]},
                       *side));
      }
      continue;
    }
    if (passage_of(arg.type) == Passage::ByAddress) {
      if (!arg.is<ir::RegisterIdx>()) {
        return unsupported(
            span, "a call argument passed by address that is not a register");
      }
      if (next_arg >= ARG_REG_COUNT) {
        push(make_inst(
            MOp::Addr, 8, Operand{T0},
            Operand{SlotRef{vreg_of(arg.as_register(), arg.type), 0}}));
        spill(Operand{T0});
      } else {
        push(make_inst(
            MOp::Addr, 8, Operand{ARG_REGS[next_arg++]},
            Operand{SlotRef{vreg_of(arg.as_register(), arg.type), 0}}));
      }
      continue;
    }
    if (passage_of(arg.type) == Passage::TwoWord) {
      if (next_arg + 1 >= ARG_REG_COUNT) {
        if (arg.is<ir::RegisterIdx>()) {
          const u32 vreg = vreg_of(arg.as_register(), arg.type);
          push(make_inst(MOp::Ldr, 8, Operand{T0}, Operand{SlotRef{vreg, 0}}));
          spill(Operand{T0});
          push(make_inst(MOp::Ldr, 8, Operand{T0}, Operand{SlotRef{vreg, 8}}));
          spill(Operand{T0});
          continue;
        }
        return unsupported(span, "a two-word call argument with no lowering");
      }
      if (arg.is<ir::ImmutableIdx>() && tag == ir::TypeTag::Str) {
        const ir::Immutable& imm = storage_.immutables()[arg.as_immutable()];
        const std::string_view text = strings_.get(imm.data.str_id_value);
        const SymbolRef symbol = string_ref(rodata_.name(rodata_.intern(text)));
        push(make_inst(MOp::LoadAddr, 8, Operand{ARG_REGS[next_arg++]},
                       Operand{symbol}));
        emit_move(Operand{ARG_REGS[next_arg++]},
                  Operand{Imm{static_cast<i64>(text.size())}});
      } else if (arg.is<ir::RegisterIdx>()) {
        const u32 vreg = vreg_of(arg.as_register(), arg.type);
        push(make_inst(MOp::Ldr, 8, Operand{ARG_REGS[next_arg++]},
                       Operand{SlotRef{vreg, 0}}));
        push(make_inst(MOp::Ldr, 8, Operand{ARG_REGS[next_arg++]},
                       Operand{SlotRef{vreg, 8}}));
      } else {
        return unsupported(span, "a two-word call argument with no lowering");
      }
      continue;
    }
    auto value = scalar_of(arg);
    if (!value.has_value()) {
      return unsupported(span, "a call argument with no lowering");
    }
    if (next_arg >= ARG_REG_COUNT) {
      spill(*value);
    } else {
      emit_move(Operand{ARG_REGS[next_arg++]}, *value);
    }
  }
  const ir::Operand& callee = callee_op;
  std::string symbol;
  if (callee.is<ir::FunctionIdx>()) {
    symbol = ".Lfn." + std::to_string(callee.as_function().idx);
  } else if (callee.is<ir::ParametricCalleeIdx>()) {
    // A parametric callee carries the instantiated function it resolved
    // to; that is the body to call.
    const ir::ParametricCallee& pcallee =
        storage_.parametric_callees()[callee.as_parametric_callee()];
    if (!pcallee.function.is_valid()) {
      return unsupported(span, "a parametric callee with no concrete function");
    }
    symbol = ".Lfn." + std::to_string(pcallee.function.idx);
  } else if (callee.is<ir::ExternalFunctionIdx>()) {
    symbol = std::string(strings_.get(
        storage_.external_functions()[callee.as_external_function()]
            .meta.name));
  } else if (!indirect) {
    return unsupported(span, "a callee with no spelling");
  }
  const bool sited =
      backtrace_ && current_instr_idx_.idx < site_names_.size() &&
      site_names_[current_instr_idx_.idx] != str::EMPTY_STRING_ID;
  const u32 call_label = sited ? body_.label_count++ : MInst::NO_LABEL;
  const u32 symbol_id = indirect ? MInst::NO_LABEL : string_ref(symbol).id;
  if (indirect) {
    constexpr Reg TARGET = Reg::X19;
    push(make_inst(MOp::Ldr, 8, Operand{TARGET},
                   Operand{SlotRef{closure_vreg, 0}}));
    MInst call = make_inst(MOp::Blr, 8, Operand{TARGET});
    call.label = call_label;
    push(call);
  } else {
    // A direct call carries the callee's name to the encoder, which
    // leaves a call26 relocation for external names; the backend
    // resolves names this object defines to a relative branch.
    MInst call = make_inst(MOp::Bl, 8, Operand{SymbolRef{symbol_id}});
    call.label = call_label;
    push(call);
  }
  if (sited) {
    body_.call_sites.push_back(Body::CallSite{
        call_label,
        std::string(strings_.get(site_names_[current_instr_idx_.idx]))});
  }
  if (instr.dst.is_valid() && !aggregate_result) {
    const ir::TypeIdx dst_type = storage_.registers()[instr.dst].type;
    const ir::TypeTag tag = storage_.types()[dst_type.idx].tag;
    const u64 size = storage_.layout_of(dst_type, width_).size;
    const u32 vreg = vreg_of(instr.dst, dst_type);
    if (tag == ir::TypeTag::F32 || tag == ir::TypeTag::F64) {
      push(make_inst(MOp::StrF, tag == ir::TypeTag::F32 ? 4 : 8,
                     Operand{ARG_FREGS[0]}, Operand{SlotRef{vreg, 0}}));
    } else if (size <= 8) {
      push(make_inst(MOp::Str, 8, Operand{A0}, Operand{SlotRef{vreg, 0}}));
    } else {
      // A multiword result lives in this vreg's slot; mark it so a
      // later projection reads the words instead of treating the first
      // one as a pointer to the value.
      alloca_storage_.insert(vreg);
      push(make_inst(MOp::Str, 8, Operand{A0}, Operand{SlotRef{vreg, 0}}));
      push(make_inst(MOp::Str, 8, Operand{A1}, Operand{SlotRef{vreg, 8}}));
    }
  }
  return true;
}

}  // namespace

base::Result<Body, EmitError> select_function(const SelectContext& context) {
  Selector selector(context);
  return selector.run();
}

}  // namespace codegen::direct::aarch64
