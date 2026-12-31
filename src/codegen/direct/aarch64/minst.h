// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <array>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "codegen/direct/aarch64/isa.h"
#include "fpag/base/numeric.h"

namespace codegen::direct::aarch64 {

struct VReg {
  u32 index = 0;
};

struct Imm {
  i64 value = 0;
};

using RegRef = std::variant<VReg, Reg>;

struct Mem {
  std::optional<RegRef> base;
  i32 disp = 0;
};

// Builds a Mem with every byte defined. A caller writing `Mem{...}`
// designates only the fields it names, leaving the optionals' interior
// padding bytes indeterminate; zeroing first keeps Mem comparable by
// byte everywhere. Accepts a Reg, a VReg, a RegRef, an optional<RegRef>,
// or std::nullopt for the base.
template <typename Base>
Mem make_mem(Base&& base, i32 disp) {
  Mem value{};
  value.base = std::optional<RegRef>(std::forward<Base>(base));
  value.disp = disp;
  return value;
}

struct Label {
  u32 id = 0;
};

struct SymbolRef {
  u32 id = 0;
};

struct SlotRef {
  u32 vreg = 0;
  i32 offset = 0;
};

// The conversion a Fcvt instruction performs.
enum class FcvtMode : u8 {
  F64ToI64,
  F32ToI64,
  F64ToIU64,
  F32ToIU64,
  F64ToI32,
  F32ToI32,
  F64ToIU32,
  F32ToIU32,
  I64ToF64,
  U64ToF64,
  I32ToF64,
  U32ToF64,
  I64ToF32,
  U64ToF32,
  I32ToF32,
  U32ToF32,
  F64ToF32,
  F32ToF64,
};

using Operand = std::variant<std::monostate,
                             VReg,
                             Reg,
                             Imm,
                             Mem,
                             Label,
                             SymbolRef,
                             SlotRef,
                             FcvtMode>;

// Branch conditions, numbered so the inverse condition is the value
// with its low bit flipped, as the encoding arranges them.
enum class Cond : u8 {
  Eq = 0,
  Ne,
  Cs,
  Cc,
  Mi,
  Pl,
  Vs,
  Vc,
  Hi,
  Ls,
  Ge,
  Lt,
  Gt,
  Le,
  Al,
  Nv,
};

constexpr Cond negate(const Cond cond) {
  return static_cast<Cond>(static_cast<u8>(cond) ^ 1u);
}

enum class MOp : u8 {
  // Wide moves: [dst, Imm{imm16}, Imm{shift}] with shift 0, 16, 32 or
  // 48. The selector's materializer breaks a 64-bit constant into
  // these; no other emitter spells them.
  Movz,
  Movk,
  Movn,
  // Register move (ORR with the zero register).
  MovReg,
  Addi,
  Subi,
  Add,
  Sub,
  Mul,
  Umulh,
  Mulh,
  Sdiv,
  Udiv,
  Lsl,
  Lsr,
  Asr,
  LslImm,
  LsrImm,
  AsrImm,
  And,
  Or,
  Eor,
  Andi,
  Ori,
  Eori,
  // Compare and test: [operand, operand-or-immediate], writing flags
  // only. The immediate operand is encodable or the selector has
  // materialized it already.
  Cmp,
  Tst,
  Csel,
  Cset,
  Ldrb,
  Ldrsb,
  Ldrh,
  Ldrsh,
  Ldrsw,
  Ldr,
  Strb,
  Strh,
  Str,
  LdrF,
  StrF,
  Fadd,
  Fsub,
  Fmul,
  Fdiv,
  Fmax,
  Fmin,
  // [rn, rm] or [rn] against zero, by width.
  Fcmp,
  Fcvt,
  // Register move within or between the files (FMOV): the encoder
  // reads the operand classes to pick the form.
  FmovReg,
  // [dst, Imm{imm8}] with the modified floating-point immediate.
  FmovImm,
  Fneg,
  Fabs,
  B,
  Bl,
  Br,
  Blr,
  Bcond,
  Cbz,
  Cbnz,
  // [dst, SymbolRef|Label]: the page half of an address. Only the
  // backend's expansion and jump widening spell it.
  Adrp,
  // A materialized constant, expanded by the allocator into the
  // movz/movk/movn chain for the destination. The only instruction the
  // selector uses to say "load this constant".
  MovImm,
  // The address of a vreg's frame slot, resolved by the allocator.
  Addr,
  // The address of a data symbol, expanded by the backend into an
  // Adrp/Add pair.
  LoadAddr,
  Svc,
  Brk,
  Ret,
  Nop,
};

// The allocator's three questions about an opcode, answered in one
// table so adding an opcode cannot leave the answers out of step.
struct OpTraits {
  bool writes_result = false;
  bool is_float = false;
  bool needs_register_operands = false;
};

constexpr OpTraits op_traits(const MOp op) {
  switch (op) {
    case MOp::Movz:
    case MOp::Movk:
    case MOp::Movn:
    case MOp::MovReg:
    case MOp::Addr:
    case MOp::MovImm:
    case MOp::LoadAddr:
    case MOp::Adrp:
    case MOp::Ldrb:
    case MOp::Ldrsb:
    case MOp::Ldrh:
    case MOp::Ldrsh:
    case MOp::Ldrsw:
    case MOp::Ldr: return {.writes_result = true};
    case MOp::Addi:
    case MOp::Subi:
    case MOp::Andi:
    case MOp::Ori:
    case MOp::Eori:
    case MOp::LslImm:
    case MOp::LsrImm:
    case MOp::AsrImm: return {.writes_result = true};
    case MOp::Add:
    case MOp::Sub:
    case MOp::And:
    case MOp::Or:
    case MOp::Eor:
      return {.writes_result = true, .needs_register_operands = true};
    case MOp::Mul:
    case MOp::Umulh:
    case MOp::Mulh:
    case MOp::Sdiv:
    case MOp::Udiv:
    case MOp::Lsl:
    case MOp::Lsr:
    case MOp::Asr:
      return {.writes_result = true, .needs_register_operands = true};
    case MOp::Fadd:
    case MOp::Fsub:
    case MOp::Fmul:
    case MOp::Fdiv:
    case MOp::Fmax:
    case MOp::Fmin:
      return {.writes_result = true,
              .is_float = true,
              .needs_register_operands = true};
    case MOp::Fcvt:
    case MOp::FmovReg:
    case MOp::FmovImm:
    case MOp::Fneg:
    case MOp::Fabs:
    case MOp::LdrF: return {.writes_result = true, .is_float = true};
    case MOp::StrF: return {.is_float = true};
    case MOp::Fcmp: return {.is_float = true, .needs_register_operands = true};
    case MOp::Cmp:
    case MOp::Tst:
    case MOp::Csel: return {.needs_register_operands = true};
    case MOp::Cset: return {.writes_result = true};
    case MOp::Cbz:
    case MOp::Cbnz:
    case MOp::Br:
    case MOp::Blr: return {.needs_register_operands = true};
    default: return {};
  }
}

struct MInst {
  MOp op = MOp::Nop;
  std::array<Operand, 3> ops{};
  u8 count = 0;
  // Access or precision width in bytes: load/store size, 4 for a
  // single-precision float instruction, 8 for double.
  u8 width = 8;
  Cond cond = Cond::Eq;
  // Registers this instruction writes beyond its operands, as a bitmask
  // indexed by `static_cast<u8>(Reg)`. Inline asm uses this for the
  // clobbers an instruction doesn't name; the frame save scan reads it.
  u64 extra_def = 0;
  static constexpr u32 NO_LABEL = 0xffffffff;
  u32 label = NO_LABEL;
  // The IR instruction this machine instruction was selected from,
  // or NO_SRC for allocator-made instructions.
  static constexpr u32 NO_SRC = 0xffffffff;
  u32 src = NO_SRC;

  const Operand& at(const u32 index) const { return ops[index]; }
};

// The operands an ALU instruction encodes: the immediate form uses
// `immediate`, the register form uses `rs1` and `rs2`. The encoder and
// printer share this so both choose the same form.
struct AluOperands {
  const Operand* immediate = nullptr;
  const Operand* rs1 = nullptr;
  const Operand* rs2 = nullptr;
};

inline AluOperands alu_operands(const MInst& inst) {
  AluOperands result;
  if (inst.count > 2 && std::holds_alternative<Imm>(inst.at(2))) {
    result.immediate = &inst.at(2);
    result.rs1 = &inst.at(1);
  } else {
    if (inst.count > 1) {
      result.rs1 = &inst.at(1);
    }
    if (inst.count > 2) {
      result.rs2 = &inst.at(2);
    }
  }
  return result;
}

inline MInst make_inst(const MOp op, const u8 width) {
  MInst inst;
  inst.op = op;
  inst.width = width;
  return inst;
}

inline MInst make_inst(const MOp op, const u8 width, Operand a) {
  MInst inst = make_inst(op, width);
  inst.ops[0] = a;
  inst.count = 1;
  return inst;
}

inline MInst make_inst(const MOp op, const u8 width, Operand a, Operand b) {
  MInst inst = make_inst(op, width, a);
  inst.ops[1] = b;
  inst.count = 2;
  return inst;
}

inline MInst make_inst(const MOp op,
                       const u8 width,
                       Operand a,
                       Operand b,
                       Operand c) {
  MInst inst = make_inst(op, width, a, b);
  inst.ops[2] = c;
  inst.count = 3;
  return inst;
}

struct Body {
  struct CallSite {
    u32 label = 0;
    std::string site;
  };
  std::vector<MInst> insts;
  std::vector<CallSite> call_sites;
  std::vector<u32> vreg_types;
  std::vector<u32> vreg_sizes;
  std::vector<bool> vreg_signed;
  std::vector<bool> vreg_float;
  std::vector<std::string> symbols;
  std::unordered_map<u32, u32> block_labels;
  u32 label_count = 0;
  bool uses_sret = false;
  // Stack bytes reserved for arguments past the eight register ones.
  u32 outgoing = 0;
  // IR register index -> dense vreg index, for the debug records.
  std::unordered_map<u32, u32> vreg_index;
};

}  // namespace codegen::direct::aarch64
