// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "codegen/direct/aarch64/encoder.h"

#include <cstdint>
#include <optional>
#include <variant>

#include "codegen/direct/aarch64/isa.h"
#include "codegen/direct/aarch64/minst.h"
#include "debug/dcheck.h"
#include "fpag/base/numeric.h"

namespace codegen::direct::aarch64 {
namespace {

u32 reg(const Operand& operand) {
  if (const Reg* value = std::get_if<Reg>(&operand); value != nullptr) {
    return reg_code(*value);
  }
  return 0;
}

i64 imm(const Operand& operand) {
  if (const Imm* value = std::get_if<Imm>(&operand); value != nullptr) {
    return value->value;
  }
  return 0;
}

const Label* label_of(const Operand& operand) {
  return std::get_if<Label>(&operand);
}

const SymbolRef* symbol_of(const Operand& operand) {
  return std::get_if<SymbolRef>(&operand);
}

// The add/sub immediate fields for a semantic value the selector has
// already checked: (shift << 22) | (imm12 << 10).
u32 addsub_imm_fields(const i64 value) {
  DCHECK(fits_add_imm(value));
  if (value > 4095) {
    return (1u << 22) | (static_cast<u32>(value >> 12) << 10);
  }
  return static_cast<u32>(value) << 10;
}

u32 logical_imm_fields(const u64 value) {
  u32 encoding = 0;
  const bool ok = encode_logical_imm(value, encoding);
  DCHECK(ok);
  return encoding;
}

// The scaled-form base for one load/store and its unscaled twin (the
// same word with bit 22 clear), plus the access size the displacement
// scales by. The encoder picks the form from the displacement.
struct MemForm {
  u32 scaled = 0;
  u32 scale = 0;
};

MemForm mem_form(const MOp op, const u8 width) {
  const bool wide = width == 8;
  switch (op) {
    case MOp::Ldr: return {wide ? 0xF9400000u : 0xB9400000u, wide ? 3u : 2u};
    case MOp::Str: return {wide ? 0xF9000000u : 0xB9000000u, wide ? 3u : 2u};
    case MOp::Ldrb: return {0x39400000u, 0};
    case MOp::Ldrsb: return {wide ? 0x39800000u : 0x39C00000u, 0};
    case MOp::Ldrh: return {0x79400000u, 1};
    case MOp::Ldrsh: return {wide ? 0x79800000u : 0x79C00000u, 1};
    case MOp::Ldrsw: return {0xB9800000u, 2};
    case MOp::Strb: return {0x39000000u, 0};
    case MOp::Strh: return {0x79000000u, 1};
    case MOp::LdrF: return {wide ? 0xFD400000u : 0xBD400000u, wide ? 3u : 2u};
    case MOp::StrF: return {wide ? 0xFD000000u : 0xBD000000u, wide ? 3u : 2u};
    default: return {};
  }
}

u32 fcvt_base(const FcvtMode mode) {
  switch (mode) {
    case FcvtMode::F64ToI64: return 0x9E780000u;
    case FcvtMode::F32ToI64: return 0x9E380000u;
    case FcvtMode::F64ToIU64: return 0x9E790000u;
    case FcvtMode::F32ToIU64: return 0x9E390000u;
    case FcvtMode::F64ToI32: return 0x1E780000u;
    case FcvtMode::F32ToI32: return 0x1E380000u;
    case FcvtMode::F64ToIU32: return 0x1E790000u;
    case FcvtMode::F32ToIU32: return 0x1E390000u;
    case FcvtMode::I64ToF64: return 0x9E620000u;
    case FcvtMode::U64ToF64: return 0x9E630000u;
    case FcvtMode::I32ToF64: return 0x1E620000u;
    case FcvtMode::U32ToF64: return 0x1E630000u;
    case FcvtMode::I64ToF32: return 0x9E220000u;
    case FcvtMode::U64ToF32: return 0x9E230000u;
    case FcvtMode::I32ToF32: return 0x1E220000u;
    case FcvtMode::U32ToF32: return 0x1E230000u;
    case FcvtMode::F64ToF32: return 0x1E624000u;
    case FcvtMode::F32ToF64: return 0x1E22C000u;
  }
  return 0;
}

// Re-embed one label displacement into a word emitted with a zero
// placeholder, by the patch's form.
u32 patch_word(const u32 word,
               const PatchForm form,
               const i64 delta,
               const u64 at) {
  const u32 value = static_cast<u32>(delta);
  switch (form) {
    case PatchForm::Branch26:
      return (word & 0xFC000000u) | ((value >> 2) & 0x03FFFFFFu);
    case PatchForm::Cond19:
    case PatchForm::Cb19:
      return (word & 0xFF00001Fu) | (((value >> 2) & 0x7FFFFu) << 5);
    case PatchForm::Adr: {
      const u32 imm = value & 0x1FFFFFu;
      return (word & 0x9F00001Fu) | ((imm & 3u) << 29) |
             (((imm >> 2) & 0x7FFFFu) << 5);
    }
    case PatchForm::Adrp: {
      const i64 at_signed = static_cast<i64>(at);
      const i64 target = at_signed + delta;
      const i64 pages = (target >> 12) - (at_signed >> 12);
      const u32 imm = static_cast<u32>(pages) & 0x1fffffu;
      return (word & 0x9F00001Fu) | ((imm & 3u) << 29) |
             (((imm >> 2) & 0x7ffffu) << 5);
    }
  }
  return word;
}

}  // namespace

Encoded encode(const Body& body) {
  Encoded encoded;
  encoded.bytes.reserve(body.insts.size() * 4);
  // A body built outside the backend need not have label_count set, so
  // the largest label still decides the table size. At run time the
  // backend has already set the count and this walk only confirms it.
  u32 labels = body.label_count;
  for (const MInst& inst : body.insts) {
    if (inst.label != MInst::NO_LABEL && inst.label >= labels) {
      labels = inst.label + 1;
    }
  }
  encoded.label_offsets.assign(labels, 0);
  const auto symbol_patch = [&](const u64 offset, const SymbolRef& symbol,
                                const u32 type) {
    if (symbol.id < body.symbols.size()) {
      encoded.patches.push_back(
          Encoded::Patch{.offset = offset,
                         .label = 0,
                         .symbol = body.symbols[symbol.id],
                         .type = type,
                         .form = PatchForm::Branch26});
    }
  };
  const auto label_patch = [&](const u64 offset, const u32 label,
                               const PatchForm form) {
    encoded.patches.push_back(Encoded::Patch{.offset = offset,
                                             .label = label,
                                             .symbol = "",
                                             .type = 0,
                                             .form = form});
  };
  for (const MInst& inst : body.insts) {
    encoded.inst_offsets.push_back(encoded.bytes.size());
    if (inst.label != MInst::NO_LABEL) {
      encoded.label_offsets[inst.label] =
          static_cast<u64>(encoded.bytes.size());
    }
    const u64 at = encoded.bytes.size();
    u32 word = 0;
    switch (inst.op) {
      case MOp::Movz:
      case MOp::Movk:
      case MOp::Movn: {
        const u32 base = inst.op == MOp::Movz   ? 0xD2800000u
                         : inst.op == MOp::Movk ? 0xF2800000u
                                                : 0x92800000u;
        word = base | (static_cast<u32>(imm(inst.at(2)) / 16) << 21) |
               (static_cast<u32>(imm(inst.at(1)) & 0xffff) << 5) |
               reg(inst.at(0));
        break;
      }
      case MOp::MovReg:
        word = 0xAA000000u | reg(inst.at(1)) << 16 | reg_code(ZERO) << 5 |
               reg(inst.at(0));
        break;
      case MOp::Addi:
      case MOp::Subi: {
        if (const SymbolRef* symbol = symbol_of(inst.at(2));
            symbol != nullptr) {
          // The Add half of a backend-expanded LoadAddr pair: the
          // linker writes the low 12 bits here.
          DCHECK(inst.op == MOp::Addi);
          symbol_patch(at, *symbol, R_AARCH64_ADD_ABS_LO12_NC);
          word = 0x91000000u | reg(inst.at(1)) << 5 | reg(inst.at(0));
          break;
        }
        const i64 raw = imm(inst.at(2));
        const u32 src = reg(inst.at(1));
        DCHECK(std::holds_alternative<Imm>(inst.at(2)));
        const u32 base = inst.op == MOp::Addi ? 0x91000000u : 0xD1000000u;
        word = base | addsub_imm_fields(raw) | src << 5 | reg(inst.at(0));
        break;
      }
      case MOp::Add:
      case MOp::Sub: {
        const u32 base = inst.op == MOp::Add ? 0x8B000000u : 0xCB000000u;
        word = base | reg(inst.at(2)) << 16 | reg(inst.at(1)) << 5 |
               reg(inst.at(0));
        break;
      }
      case MOp::And:
      case MOp::Or:
      case MOp::Eor: {
        const u32 base = inst.op == MOp::And  ? 0x8A000000u
                         : inst.op == MOp::Or ? 0xAA000000u
                                              : 0xCA000000u;
        word = base | reg(inst.at(2)) << 16 | reg(inst.at(1)) << 5 |
               reg(inst.at(0));
        break;
      }
      case MOp::Andi:
      case MOp::Ori:
      case MOp::Eori: {
        const u32 base = inst.op == MOp::Andi  ? 0x92000000u
                         : inst.op == MOp::Ori ? 0xB2000000u
                                               : 0xD2000000u;
        word = base | logical_imm_fields(static_cast<u64>(imm(inst.at(2)))) |
               reg(inst.at(1)) << 5 | reg(inst.at(0));
        break;
      }
      case MOp::Cmp: {
        if (const Imm* value = std::get_if<Imm>(&inst.at(1));
            value != nullptr) {
          word = 0xF1000000u | addsub_imm_fields(value->value) |
                 reg(inst.at(0)) << 5 | 31u;
        } else {
          word =
              0xEB000000u | reg(inst.at(1)) << 16 | reg(inst.at(0)) << 5 | 31u;
        }
        break;
      }
      case MOp::Tst: {
        if (const Imm* value = std::get_if<Imm>(&inst.at(1));
            value != nullptr) {
          word = 0xF2000000u |
                 logical_imm_fields(static_cast<u64>(value->value)) |
                 reg(inst.at(0)) << 5 | 31u;
        } else {
          word =
              0xEA000000u | reg(inst.at(1)) << 16 | reg(inst.at(0)) << 5 | 31u;
        }
        break;
      }
      case MOp::Mul:
      case MOp::Umulh:
      case MOp::Mulh: {
        const u32 base = inst.op == MOp::Mul     ? 0x9B000000u
                         : inst.op == MOp::Umulh ? 0x9BC00000u
                                                 : 0x9B400000u;
        word = base | reg(inst.at(2)) << 16 | 31u << 10 | reg(inst.at(1)) << 5 |
               reg(inst.at(0));
        break;
      }
      case MOp::Sdiv:
      case MOp::Udiv: {
        const u32 base = inst.op == MOp::Sdiv ? 0x9AC00C00u : 0x9AC00800u;
        word = base | reg(inst.at(2)) << 16 | reg(inst.at(1)) << 5 |
               reg(inst.at(0));
        break;
      }
      case MOp::Lsl:
      case MOp::Lsr:
      case MOp::Asr: {
        const u32 base = inst.op == MOp::Lsl   ? 0x9AC02000u
                         : inst.op == MOp::Lsr ? 0x9AC02400u
                                               : 0x9AC02800u;
        word = base | reg(inst.at(2)) << 16 | reg(inst.at(1)) << 5 |
               reg(inst.at(0));
        break;
      }
      case MOp::LslImm:
      case MOp::LsrImm:
      case MOp::AsrImm: {
        const bool wide = inst.width == 8;
        const u32 bits = wide ? 64 : 32;
        const u32 amount = static_cast<u32>(imm(inst.at(2)));
        u32 immr = 0;
        u32 imms = 0;
        u32 base = 0;
        if (inst.op == MOp::AsrImm) {
          base = wide ? 0x93400000u : 0x13000000u;
          immr = amount;
          imms = bits - 1;
        } else {
          base = wide ? 0xD3400000u : 0x53000000u;
          if (inst.op == MOp::LslImm) {
            immr = (bits - amount) % bits;
            imms = bits - 1 - amount;
          } else {
            immr = amount;
            imms = bits - 1;
          }
        }
        word = base | immr << 16 | imms << 10 | reg(inst.at(1)) << 5 |
               reg(inst.at(0));
        break;
      }
      case MOp::Csel:
        word = 0x9A800000u | reg(inst.at(2)) << 16 |
               static_cast<u32>(inst.cond) << 12 | reg(inst.at(1)) << 5 |
               reg(inst.at(0));
        break;
      case MOp::Cset:
        word = 0x9A800400u | 31u << 16 |
               static_cast<u32>(negate(inst.cond)) << 12 | 31u << 5 |
               reg(inst.at(0));
        break;
      case MOp::Ldrb:
      case MOp::Ldrsb:
      case MOp::Ldrh:
      case MOp::Ldrsh:
      case MOp::Ldrsw:
      case MOp::Ldr:
      case MOp::Strb:
      case MOp::Strh:
      case MOp::Str:
      case MOp::LdrF:
      case MOp::StrF: {
        const Mem& mem = std::get<Mem>(inst.at(1));
        DCHECK(mem.base.has_value());
        DCHECK(std::holds_alternative<Reg>(*mem.base));
        const Reg base_reg = std::holds_alternative<Reg>(*mem.base)
                                 ? std::get<Reg>(*mem.base)
                                 : ZERO;
        const MemForm form = mem_form(inst.op, inst.width);
        const i64 disp = mem.disp;
        const i64 scaled = disp >> form.scale;
        if (disp >= 0 && (disp & ((1 << form.scale) - 1)) == 0 &&
            scaled < 4096) {
          word = form.scaled | static_cast<u32>(scaled) << 10 |
                 reg_code(base_reg) << 5 | reg(inst.at(0));
        } else {
          DCHECK(disp >= -256 && disp <= 255);
          word = (form.scaled & ~0x01000000u) |
                 (static_cast<u32>(disp) & 0x1ffu) << 12 |
                 reg_code(base_reg) << 5 | reg(inst.at(0));
        }
        break;
      }
      case MOp::Fadd:
      case MOp::Fsub:
      case MOp::Fmul:
      case MOp::Fdiv:
      case MOp::Fmax:
      case MOp::Fmin: {
        u32 base = 0;
        switch (inst.op) {
          case MOp::Fadd: base = 0x1E202800u; break;
          case MOp::Fsub: base = 0x1E203800u; break;
          case MOp::Fmul: base = 0x1E200800u; break;
          case MOp::Fdiv: base = 0x1E201800u; break;
          case MOp::Fmax: base = 0x1E204800u; break;
          default: base = 0x1E205800u; break;
        }
        if (inst.width == 8) {
          base += 0x400000u;
        }
        word = base | reg(inst.at(2)) << 16 | reg(inst.at(1)) << 5 |
               reg(inst.at(0));
        break;
      }
      case MOp::Fcmp: {
        u32 base = inst.width == 8 ? 0x1E602000u : 0x1E202000u;
        if (inst.count > 1) {
          word = base | reg(inst.at(1)) << 16 | reg(inst.at(0)) << 5;
        } else {
          word = base | 8u | reg(inst.at(0)) << 5;
        }
        break;
      }
      case MOp::Fcvt: {
        const FcvtMode mode =
            inst.count > 2 && std::holds_alternative<FcvtMode>(inst.at(2))
                ? std::get<FcvtMode>(inst.at(2))
                : FcvtMode::F64ToI64;
        word = fcvt_base(mode) | reg(inst.at(1)) << 5 | reg(inst.at(0));
        break;
      }
      case MOp::FmovReg: {
        const Reg dst = std::get<Reg>(inst.at(0));
        const Reg src = std::get<Reg>(inst.at(1));
        if (is_fpr(dst) && is_fpr(src)) {
          word = (inst.width == 8 ? 0x1E604000u : 0x1E204000u) |
                 reg_code(src) << 5 | reg_code(dst);
        } else if (is_fpr(src)) {
          word = (inst.width == 8 ? 0x9E660000u : 0x1E260000u) |
                 reg_code(src) << 5 | reg_code(dst);
        } else {
          word = (inst.width == 8 ? 0x9E670000u : 0x1E270000u) |
                 reg_code(src) << 5 | reg_code(dst);
        }
        break;
      }
      case MOp::FmovImm:
        word = (inst.width == 8 ? 0x1E601000u : 0x1E201000u) |
               (static_cast<u32>(imm(inst.at(1))) & 0xffu) << 13 |
               reg(inst.at(0));
        break;
      case MOp::Fneg:
      case MOp::Fabs: {
        u32 base = 0;
        if (inst.op == MOp::Fneg) {
          base = inst.width == 8 ? 0x1E614000u : 0x1E214000u;
        } else {
          base = inst.width == 8 ? 0x1E60C000u : 0x1E20C000u;
        }
        word = base | reg(inst.at(1)) << 5 | reg(inst.at(0));
        break;
      }
      case MOp::B:
      case MOp::Bl: {
        const u32 base = inst.op == MOp::B ? 0x14000000u : 0x94000000u;
        if (const Label* label = label_of(inst.at(0)); label != nullptr) {
          label_patch(at, label->id, PatchForm::Branch26);
          word = base;
        } else if (const SymbolRef* symbol = symbol_of(inst.at(0));
                   symbol != nullptr) {
          symbol_patch(at, *symbol,
                       inst.op == MOp::B ? R_AARCH64_JUMP26 : R_AARCH64_CALL26);
          word = base;
        } else {
          word = base | (static_cast<u32>(imm(inst.at(0)) >> 2) & 0x3ffffffu);
        }
        break;
      }
      case MOp::Br: word = 0xD61F0000u | reg(inst.at(0)) << 5; break;
      case MOp::Blr: word = 0xD63F0000u | reg(inst.at(0)) << 5; break;
      case MOp::Ret: {
        const u32 rn = inst.count > 0 ? reg(inst.at(0)) : reg_code(LR);
        word = 0xD65F0000u | rn << 5;
        break;
      }
      case MOp::Bcond: {
        if (const Label* label = label_of(inst.at(0)); label != nullptr) {
          label_patch(at, label->id, PatchForm::Cond19);
          word = 0x54000000u | static_cast<u32>(inst.cond);
        } else {
          word = 0x54000000u |
                 ((static_cast<u32>(imm(inst.at(0)) >> 2) & 0x7ffffu) << 5) |
                 static_cast<u32>(inst.cond);
        }
        break;
      }
      case MOp::Cbz:
      case MOp::Cbnz: {
        const bool wide = inst.width == 8;
        const u32 base = inst.op == MOp::Cbz
                             ? (wide ? 0xB4000000u : 0x34000000u)
                             : (wide ? 0xB5000000u : 0x35000000u);
        if (const Label* label = label_of(inst.at(1)); label != nullptr) {
          label_patch(at, label->id, PatchForm::Cb19);
          word = base | reg(inst.at(0));
        } else {
          word = base |
                 ((static_cast<u32>(imm(inst.at(1)) >> 2) & 0x7ffffu) << 5) |
                 reg(inst.at(0));
        }
        break;
      }
      case MOp::Adrp: {
        if (const Label* label = label_of(inst.at(1)); label != nullptr) {
          label_patch(at, label->id, PatchForm::Adrp);
          word = 0x90000000u | reg(inst.at(0));
        } else if (const SymbolRef* symbol = symbol_of(inst.at(1));
                   symbol != nullptr) {
          symbol_patch(at, *symbol, R_AARCH64_ADR_PREL_PG_HI21);
          word = 0x90000000u | reg(inst.at(0));
        } else {
          const i64 pages = imm(inst.at(1));
          const u32 v = static_cast<u32>(pages) & 0x1fffffu;
          word = 0x90000000u | ((v & 3u) << 29) | (((v >> 2) & 0x7ffffu) << 5) |
                 reg(inst.at(0));
        }
        break;
      }
      case MOp::Svc: {
        const u32 code = inst.count > 0 ? static_cast<u32>(imm(inst.at(0))) : 0;
        word = 0xD4000001u | (code & 0xffffu) << 5;
        break;
      }
      case MOp::Brk: {
        const u32 code = inst.count > 0 ? static_cast<u32>(imm(inst.at(0))) : 0;
        word = 0xD4200000u | (code & 0xffffu) << 5;
        break;
      }
      default:
        // Addr and LoadAddr reach the encoder only if allocation or
        // the backend expansion missed one.
        DCHECK(inst.op == MOp::Nop);
        word = 0xD503201Fu;
        break;
    }
    const u32 bytes = word;
    encoded.bytes.push_back(static_cast<u8>(bytes));
    encoded.bytes.push_back(static_cast<u8>(bytes >> 8));
    encoded.bytes.push_back(static_cast<u8>(bytes >> 16));
    encoded.bytes.push_back(static_cast<u8>(bytes >> 24));
  }
  for (const Encoded::Patch& patch : encoded.patches) {
    if (!patch.symbol.empty() || patch.label >= encoded.label_offsets.size()) {
      continue;
    }
    const u64 target = encoded.label_offsets[patch.label];
    const i64 delta = static_cast<i64>(target) - static_cast<i64>(patch.offset);
    u32 word = static_cast<u32>(encoded.bytes[patch.offset]) |
               static_cast<u32>(encoded.bytes[patch.offset + 1]) << 8 |
               static_cast<u32>(encoded.bytes[patch.offset + 2]) << 16 |
               static_cast<u32>(encoded.bytes[patch.offset + 3]) << 24;
    word = patch_word(word, patch.form, delta, patch.offset);
    encoded.bytes[patch.offset] = static_cast<u8>(word);
    encoded.bytes[patch.offset + 1] = static_cast<u8>(word >> 8);
    encoded.bytes[patch.offset + 2] = static_cast<u8>(word >> 16);
    encoded.bytes[patch.offset + 3] = static_cast<u8>(word >> 24);
  }
  return encoded;
}

}  // namespace codegen::direct::aarch64
