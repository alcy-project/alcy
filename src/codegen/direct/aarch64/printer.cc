// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "codegen/direct/aarch64/printer.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <optional>
#include <span>
#include <string>
#include <unordered_set>
#include <variant>
#include <vector>

#include "codegen/direct/aarch64/isa.h"
#include "codegen/direct/aarch64/minst.h"
#include "codegen/object/elf64.h"
#include "fpag/base/numeric.h"

namespace codegen::direct::aarch64 {
namespace {

// Register 31 is the stack pointer or the zero register by context;
// the plain name is the zero register, and the contexts that read a
// base or an add/sub immediate ask for the stack spelling instead.
std::string reg_name(const Reg reg) {
  if (is_fpr(reg)) {
    return "v" + std::to_string(reg_code(reg));
  }
  if (reg_code(reg) == 31) {
    return "xzr";
  }
  return "x" + std::to_string(reg_code(reg));
}

std::string reg_name_sp(const Reg reg) {
  if (reg_code(reg) == 31 && !is_fpr(reg)) {
    return "sp";
  }
  return reg_name(reg);
}

// The 32-bit spelling of a general register, for the forms that name
// a W register.
std::string reg_name_w(const Reg reg) {
  if (reg_code(reg) == 31) {
    return "wzr";
  }
  return "w" + std::to_string(reg_code(reg));
}

std::string reg_name_wide(const Reg reg, const bool wide) {
  return wide ? reg_name(reg) : reg_name_w(reg);
}

std::string freg_name(const Reg reg, const u8 width) {
  return (width == 4 ? "s" : "d") + std::to_string(reg_code(reg));
}

const char* cond_suffix(const Cond cond) {
  switch (cond) {
    case Cond::Eq: return "eq";
    case Cond::Ne: return "ne";
    case Cond::Cs: return "cs";
    case Cond::Cc: return "cc";
    case Cond::Mi: return "mi";
    case Cond::Pl: return "pl";
    case Cond::Vs: return "vs";
    case Cond::Vc: return "vc";
    case Cond::Hi: return "hi";
    case Cond::Ls: return "ls";
    case Cond::Ge: return "ge";
    case Cond::Lt: return "lt";
    case Cond::Gt: return "gt";
    case Cond::Le: return "le";
    case Cond::Al: return "al";
    case Cond::Nv: return "nv";
  }
  return "eq";
}

// Mangled names may carry ':' which GNU as reads as a label suffix.
std::string asm_name(const std::string& name) {
  std::string out = name;
  for (char& c : out) {
    if (c == ':') {
      c = '_';
    }
  }
  return out;
}

std::string symbol_name(const SymbolRef symbol, const Body& body) {
  if (symbol.id < body.symbols.size()) {
    return body.symbols[symbol.id];
  }
  return "alcy.str." + std::to_string(symbol.id);
}

// Decode an FMOV immediate back to the value it spells, for printing:
// the exponent field counts in [-3, 4] around 1.f.
std::string fmov_imm_text(const u8 imm8) {
  const u32 x = (imm8 >> 4) & 7u;
  const i32 e = x <= 3 ? static_cast<i32>(x) + 1 : static_cast<i32>(x) - 7;
  const f64 mantissa = 1.0 + static_cast<f64>(imm8 & 0xfu) / 16.0;
  f64 value = std::ldexp(mantissa, e);
  if ((imm8 & 0x80u) != 0) {
    value = -value;
  }
  char buffer[64];
  std::snprintf(buffer, sizeof(buffer), "%.17g", value);
  std::string out = buffer;
  if (out.find_first_of(".eE") == std::string::npos) {
    out += ".0";
  }
  return out;
}

std::string operand(const Operand& op,
                    const Body& body,
                    const std::string& label_prefix) {
  if (const Reg* reg = std::get_if<Reg>(&op)) {
    return reg_name(*reg);
  }
  if (const Imm* imm = std::get_if<Imm>(&op)) {
    return "#" + std::to_string(imm->value);
  }
  if (const Label* label = std::get_if<Label>(&op)) {
    return label_prefix + ".L" + std::to_string(label->id);
  }
  if (const SymbolRef* symbol = std::get_if<SymbolRef>(&op)) {
    return symbol_name(*symbol, body);
  }
  if (const Mem* mem = std::get_if<Mem>(&op)) {
    std::string out = "[";
    if (mem->base.has_value()) {
      if (const Reg* reg = std::get_if<Reg>(&*mem->base)) {
        out += reg_name_sp(*reg);
      } else {
        out += "<vreg>";
      }
    }
    if (mem->disp != 0) {
      out += ", #" + std::to_string(mem->disp);
    }
    return out + "]";
  }
  if (const SlotRef* slot = std::get_if<SlotRef>(&op)) {
    return "[sp, #" + std::to_string(slot->offset) + "]";
  }
  return "<operand>";
}

// The register an operand names, in the width the instruction carries.
std::string wide_reg(const Operand& op, const u8 width) {
  if (const Reg* reg = std::get_if<Reg>(&op)) {
    return reg_name_wide(*reg, width == 8);
  }
  return "<reg>";
}

std::string fcvt_text(const MInst& inst, const Body& body) {
  const FcvtMode mode =
      inst.count > 2 && std::holds_alternative<FcvtMode>(inst.at(2))
          ? std::get<FcvtMode>(inst.at(2))
          : FcvtMode::F64ToI64;
  const char* mnemonic = "fcvtzs";
  bool dst_fpr = false;
  bool src_fpr = true;
  u8 dst_width = 8;
  u8 src_width = 8;
  switch (mode) {
    case FcvtMode::F64ToI64: mnemonic = "fcvtzs"; break;
    case FcvtMode::F32ToI64:
      mnemonic = "fcvtzs";
      src_width = 4;
      break;
    case FcvtMode::F64ToIU64: mnemonic = "fcvtzu"; break;
    case FcvtMode::F32ToIU64:
      mnemonic = "fcvtzu";
      src_width = 4;
      break;
    case FcvtMode::F64ToI32:
      mnemonic = "fcvtzs";
      dst_width = 4;
      break;
    case FcvtMode::F32ToI32:
      mnemonic = "fcvtzs";
      dst_width = 4;
      src_width = 4;
      break;
    case FcvtMode::F64ToIU32:
      mnemonic = "fcvtzu";
      dst_width = 4;
      break;
    case FcvtMode::F32ToIU32:
      mnemonic = "fcvtzu";
      dst_width = 4;
      src_width = 4;
      break;
    case FcvtMode::I64ToF64:
      mnemonic = "scvtf";
      dst_fpr = true;
      src_fpr = false;
      break;
    case FcvtMode::U64ToF64:
      mnemonic = "ucvtf";
      dst_fpr = true;
      src_fpr = false;
      break;
    case FcvtMode::I32ToF64:
      mnemonic = "scvtf";
      dst_fpr = true;
      src_fpr = false;
      src_width = 4;
      break;
    case FcvtMode::U32ToF64:
      mnemonic = "ucvtf";
      dst_fpr = true;
      src_fpr = false;
      src_width = 4;
      break;
    case FcvtMode::I64ToF32:
      mnemonic = "scvtf";
      dst_fpr = true;
      src_fpr = false;
      dst_width = 4;
      break;
    case FcvtMode::U64ToF32:
      mnemonic = "ucvtf";
      dst_fpr = true;
      src_fpr = false;
      dst_width = 4;
      break;
    case FcvtMode::I32ToF32:
      mnemonic = "scvtf";
      dst_fpr = true;
      src_fpr = false;
      dst_width = 4;
      src_width = 4;
      break;
    case FcvtMode::U32ToF32:
      mnemonic = "ucvtf";
      dst_fpr = true;
      src_fpr = false;
      dst_width = 4;
      src_width = 4;
      break;
    case FcvtMode::F64ToF32:
      mnemonic = "fcvt";
      dst_fpr = true;
      dst_width = 4;
      break;
    case FcvtMode::F32ToF64:
      mnemonic = "fcvt";
      dst_fpr = true;
      src_width = 4;
      break;
  }
  const Operand& dst = inst.at(0);
  const Operand& src = inst.at(1);
  std::string dst_text;
  std::string src_text;
  if (const Reg* reg = std::get_if<Reg>(&dst)) {
    dst_text = dst_fpr ? freg_name(*reg, dst_width)
                       : reg_name_wide(*reg, dst_width == 8);
  } else {
    dst_text = operand(dst, body, "");
  }
  if (const Reg* reg = std::get_if<Reg>(&src)) {
    src_text = src_fpr ? freg_name(*reg, src_width)
                       : reg_name_wide(*reg, src_width == 8);
  } else {
    src_text = operand(src, body, "");
  }
  return std::string(mnemonic) + " " + dst_text + ", " + src_text;
}

std::string instruction(const MInst& inst,
                        const Body& body,
                        const std::string& label_prefix,
                        const object::Object& object,
                        const u64 address) {
  const auto a = [&](u32 i) { return operand(inst.at(i), body, label_prefix); };
  switch (inst.op) {
    case MOp::Movz:
    case MOp::Movk:
    case MOp::Movn: {
      const char* mnemonic = inst.op == MOp::Movz   ? "movz"
                             : inst.op == MOp::Movk ? "movk"
                                                    : "movn";
      std::string text = std::string(mnemonic) + " " + a(0) + ", #" +
                         std::to_string(std::get<Imm>(inst.at(1)).value);
      const i64 shift = std::get<Imm>(inst.at(2)).value;
      if (shift != 0) {
        text += ", lsl #" + std::to_string(shift);
      }
      return text;
    }
    case MOp::MovReg: return "mov " + a(0) + ", " + a(1);
    case MOp::Addi:
    case MOp::Subi: {
      if (const SymbolRef* symbol = std::get_if<SymbolRef>(&inst.at(2));
          symbol != nullptr && symbol->id < body.symbols.size()) {
        return "add " + a(0) + ", " + a(1) + ", :lo12:(" +
               asm_name(body.symbols[symbol->id]) + ")";
      }
      return std::string(inst.op == MOp::Addi ? "add " : "sub ") + a(0) + ", " +
             a(1) + ", #" + std::to_string(std::get<Imm>(inst.at(2)).value);
    }
    case MOp::Add:
    case MOp::Sub:
    case MOp::And:
    case MOp::Or:
    case MOp::Eor: {
      const char* mnemonic = inst.op == MOp::Add   ? "add"
                             : inst.op == MOp::Sub ? "sub"
                             : inst.op == MOp::And ? "and"
                             : inst.op == MOp::Or  ? "orr"
                                                   : "eor";
      return std::string(mnemonic) + " " + a(0) + ", " + a(1) + ", " + a(2);
    }
    case MOp::Andi:
    case MOp::Ori:
    case MOp::Eori: {
      const char* mnemonic = inst.op == MOp::Andi  ? "and"
                             : inst.op == MOp::Ori ? "orr"
                                                   : "eor";
      return std::string(mnemonic) + " " + a(0) + ", " + a(1) + ", #" +
             std::to_string(static_cast<u64>(std::get<Imm>(inst.at(2)).value));
    }
    case MOp::Cmp:
    case MOp::Tst: {
      const char* mnemonic = inst.op == MOp::Cmp ? "cmp" : "tst";
      std::string other;
      if (const Imm* imm = std::get_if<Imm>(&inst.at(1)); imm != nullptr) {
        other = inst.op == MOp::Cmp
                    ? "#" + std::to_string(imm->value)
                    : "#" + std::to_string(static_cast<u64>(imm->value));
      } else {
        other = a(1);
      }
      return std::string(mnemonic) + " " + a(0) + ", " + other;
    }
    case MOp::Mul:
    case MOp::Umulh:
    case MOp::Mulh:
    case MOp::Sdiv:
    case MOp::Udiv: {
      const char* mnemonic = inst.op == MOp::Mul     ? "mul"
                             : inst.op == MOp::Umulh ? "umulh"
                             : inst.op == MOp::Mulh  ? "smulh"
                             : inst.op == MOp::Sdiv  ? "sdiv"
                                                     : "udiv";
      return std::string(mnemonic) + " " + a(0) + ", " + a(1) + ", " + a(2);
    }
    case MOp::Lsl:
    case MOp::Lsr:
    case MOp::Asr: {
      const char* mnemonic = inst.op == MOp::Lsl   ? "lsl"
                             : inst.op == MOp::Lsr ? "lsr"
                                                   : "asr";
      return std::string(mnemonic) + " " + a(0) + ", " + a(1) + ", " + a(2);
    }
    case MOp::LslImm:
    case MOp::LsrImm:
    case MOp::AsrImm: {
      const char* mnemonic = inst.op == MOp::LslImm   ? "lsl"
                             : inst.op == MOp::LsrImm ? "lsr"
                                                      : "asr";
      return std::string(mnemonic) + " " + wide_reg(inst.at(0), inst.width) +
             ", " + wide_reg(inst.at(1), inst.width) + ", #" +
             std::to_string(std::get<Imm>(inst.at(2)).value);
    }
    case MOp::Csel:
      return "csel " + a(0) + ", " + a(1) + ", " + a(2) + ", " +
             cond_suffix(inst.cond);
    case MOp::Cset: return "cset " + a(0) + ", " + cond_suffix(inst.cond);
    case MOp::Ldrb:
    case MOp::Ldrsb:
    case MOp::Ldrh:
    case MOp::Ldrsh:
    case MOp::Ldrsw:
    case MOp::Ldr:
    case MOp::Strb:
    case MOp::Strh:
    case MOp::Str: {
      const char* mnemonic = nullptr;
      switch (inst.op) {
        case MOp::Ldrb: mnemonic = "ldrb"; break;
        case MOp::Ldrsb: mnemonic = "ldrsb"; break;
        case MOp::Ldrh: mnemonic = "ldrh"; break;
        case MOp::Ldrsh: mnemonic = "ldrsh"; break;
        case MOp::Ldrsw: mnemonic = "ldrsw"; break;
        case MOp::Ldr: mnemonic = "ldr"; break;
        case MOp::Strb: mnemonic = "strb"; break;
        case MOp::Strh: mnemonic = "strh"; break;
        default: mnemonic = "str"; break;
      }
      const bool wide = inst.op == MOp::Ldrsw || inst.width == 8;
      return std::string(mnemonic) + " " + wide_reg(inst.at(0), wide ? 8 : 4) +
             ", " + a(1);
    }
    case MOp::LdrF:
    case MOp::StrF: {
      const Reg* reg = std::get_if<Reg>(&inst.at(0));
      const std::string name =
          reg != nullptr ? freg_name(*reg, inst.width) : a(0);
      return std::string(inst.op == MOp::LdrF ? "ldr " : "str ") + name + ", " +
             a(1);
    }
    case MOp::Fadd:
    case MOp::Fsub:
    case MOp::Fmul:
    case MOp::Fdiv:
    case MOp::Fmax:
    case MOp::Fmin: {
      const char* mnemonic = inst.op == MOp::Fadd   ? "fadd"
                             : inst.op == MOp::Fsub ? "fsub"
                             : inst.op == MOp::Fmul ? "fmul"
                             : inst.op == MOp::Fdiv ? "fdiv"
                             : inst.op == MOp::Fmax ? "fmax"
                                                    : "fmin";
      const auto f = [&](u32 i) {
        const Reg* reg = std::get_if<Reg>(&inst.at(i));
        return reg != nullptr ? freg_name(*reg, inst.width) : a(i);
      };
      return std::string(mnemonic) + " " + f(0) + ", " + f(1) + ", " + f(2);
    }
    case MOp::Fcmp: {
      const Reg* reg = std::get_if<Reg>(&inst.at(0));
      const std::string lhs =
          reg != nullptr ? freg_name(*reg, inst.width) : a(0);
      if (inst.count > 1) {
        const Reg* other = std::get_if<Reg>(&inst.at(1));
        const std::string rhs =
            other != nullptr ? freg_name(*other, inst.width) : a(1);
        return "fcmp " + lhs + ", " + rhs;
      }
      return "fcmp " + lhs + ", #0.0";
    }
    case MOp::Fcvt: return fcvt_text(inst, body);
    case MOp::FmovReg: {
      const Reg* dst = std::get_if<Reg>(&inst.at(0));
      const Reg* src = std::get_if<Reg>(&inst.at(1));
      if (dst == nullptr || src == nullptr) {
        return "fmov " + a(0) + ", " + a(1);
      }
      const auto name_of = [&](const Reg reg) {
        if (is_fpr(reg)) {
          return freg_name(reg, inst.width);
        }
        return reg_name_wide(reg, inst.width == 8);
      };
      return "fmov " + name_of(*dst) + ", " + name_of(*src);
    }
    case MOp::FmovImm: {
      const Reg* dst = std::get_if<Reg>(&inst.at(0));
      const std::string name =
          dst != nullptr ? freg_name(*dst, inst.width) : a(0);
      const u8 imm8 = static_cast<u8>(std::get<Imm>(inst.at(1)).value & 0xff);
      return "fmov " + name + ", #" + fmov_imm_text(imm8);
    }
    case MOp::Fneg:
    case MOp::Fabs: {
      const auto f = [&](u32 i) {
        const Reg* reg = std::get_if<Reg>(&inst.at(i));
        return reg != nullptr ? freg_name(*reg, inst.width) : a(i);
      };
      return std::string(inst.op == MOp::Fneg ? "fneg " : "fabs ") + f(0) +
             ", " + f(1);
    }
    case MOp::B:
    case MOp::Bl: {
      if (const Imm* imm = std::get_if<Imm>(&inst.at(0)); imm != nullptr) {
        const i64 delta = imm->value;
        const i64 target_address = static_cast<i64>(address) + delta;
        std::string target;
        for (const object::Symbol& symbol : object.symbols) {
          if (symbol.section == 0 &&
              static_cast<i64>(symbol.offset) == target_address) {
            target = symbol.name;
            break;
          }
        }
        if (target.empty()) {
          target = delta < 0 ? ". - " + std::to_string(-delta)
                             : ". + " + std::to_string(delta);
        }
        return std::string(inst.op == MOp::B ? "b " : "bl ") + target;
      }
      return std::string(inst.op == MOp::B ? "b " : "bl ") + a(0);
    }
    case MOp::Br: return "br " + a(0);
    case MOp::Blr: return "blr " + a(0);
    case MOp::Ret:
      if (inst.count > 0) {
        const Reg* reg = std::get_if<Reg>(&inst.at(0));
        if (reg != nullptr && *reg != LR) {
          return "ret " + a(0);
        }
      }
      return "ret";
    case MOp::Bcond: {
      if (const Imm* imm = std::get_if<Imm>(&inst.at(0)); imm != nullptr) {
        const i64 delta = imm->value;
        const std::string target = delta < 0 ? ". - " + std::to_string(-delta)
                                             : ". + " + std::to_string(delta);
        return "b." + std::string(cond_suffix(inst.cond)) + " " + target;
      }
      return "b." + std::string(cond_suffix(inst.cond)) + " " + a(0);
    }
    case MOp::Cbz:
    case MOp::Cbnz:
      return std::string(inst.op == MOp::Cbz ? "cbz " : "cbnz ") +
             wide_reg(inst.at(0), inst.width) + ", " + a(1);
    case MOp::Adrp: {
      if (const SymbolRef* symbol = std::get_if<SymbolRef>(&inst.at(1));
          symbol != nullptr && symbol->id < body.symbols.size()) {
        return "adrp " + a(0) + ", :pg_hi21:(" +
               asm_name(body.symbols[symbol->id]) + ")";
      }
      return "adrp " + a(0) + ", " + a(1);
    }
    case MOp::Svc: return "svc #0";
    case MOp::Nop:
    case MOp::Addr:
    case MOp::LoadAddr: return "nop";
    case MOp::MovImm: return "mov <vreg>, #imm";
  }
  return "<unknown>";
}

void emit_bytes(std::string& out, const std::vector<u8>& bytes) {
  constexpr usize PER_LINE = 16;
  for (usize at = 0; at < bytes.size(); at += PER_LINE) {
    out += "\t.byte ";
    const usize end = std::min(at + PER_LINE, bytes.size());
    for (usize i = at; i < end; ++i) {
      if (i != at) {
        out += ", ";
      }
      out += "0x";
      const u8 value = bytes[i];
      out += "0123456789abcdef"[value >> 4];
      out += "0123456789abcdef"[value & 0xf];
    }
    out += '\n';
  }
}

void emit_data_section(std::string& out,
                       const object::Object& object,
                       const u32 section_index) {
  const object::Section& section = object.sections[section_index];
  out += "\t.section " + section.name + ",\"a\",@progbits\n";
  out += "\t.balign " + std::to_string(section.align) + "\n";
  std::vector<const object::Symbol*> symbols;
  for (const object::Symbol& symbol : object.symbols) {
    if (symbol.section == section_index) {
      symbols.push_back(&symbol);
    }
  }
  std::sort(symbols.begin(), symbols.end(),
            [](const object::Symbol* a, const object::Symbol* b) {
              return a->offset < b->offset;
            });
  usize at = 0;
  for (const object::Symbol* symbol : symbols) {
    while (at < symbol->offset && at < section.bytes.size()) {
      const usize end =
          std::min(static_cast<usize>(symbol->offset), section.bytes.size());
      emit_bytes(out, std::vector<u8>(section.bytes.begin() + at,
                                      section.bytes.begin() + end));
      at = end;
    }
    if (symbol->bind == object::SymbolBind::Global) {
      out += "\t.globl " + symbol->name + "\n";
    }
    out += "\t.type " + symbol->name + ",@object\n";
    out += symbol->name + ":\n";
  }
  emit_bytes(out,
             std::vector<u8>(section.bytes.begin() + at, section.bytes.end()));
}

}  // namespace

std::string print_assembly(const object::Object& object,
                           std::span<const PrintedBody> bodies) {
  std::string out;
  out += "\t.text\n";
  out += "\t.section .text,\"ax\",@progbits\n";
  out += "\t.balign 4096\n";

  for (const object::Symbol& symbol : object.symbols) {
    if (symbol.section != 0) {
      continue;
    }
    if (symbol.bind == object::SymbolBind::Global) {
      out += "\t.globl " + asm_name(symbol.name) + "\n";
    }
    if (symbol.type == object::SymbolType::Func) {
      out += "\t.type " + asm_name(symbol.name) + ",@function\n";
    }
  }

  const std::vector<u8>& text = object.sections[0].bytes;
  std::vector<const PrintedBody*> ordered;
  for (const PrintedBody& body : bodies) {
    ordered.push_back(&body);
  }
  std::sort(ordered.begin(), ordered.end(),
            [](const PrintedBody* a, const PrintedBody* b) {
              return a->offset < b->offset;
            });
  std::unordered_set<std::string> labels;
  const auto label = [&](const std::string& name) {
    if (labels.insert(name).second) {
      out += name + ":\n";
    }
  };
  usize body_at = 0;
  usize at = 0;
  while (at < text.size()) {
    usize next = text.size();
    for (const object::Symbol& symbol : object.symbols) {
      if (symbol.section == 0 && symbol.offset > at && symbol.offset < next) {
        next = static_cast<usize>(symbol.offset);
      }
    }
    while (body_at < ordered.size() && ordered[body_at]->offset < at) {
      ++body_at;
    }
    const bool is_body =
        body_at < ordered.size() && ordered[body_at]->offset == at;
    if (is_body) {
      next = std::min(next, static_cast<usize>(ordered[body_at]->offset +
                                               ordered[body_at]->size));
    }
    for (const object::Symbol& symbol : object.symbols) {
      if (symbol.section == 0 && symbol.offset == at &&
          !(symbol.type == object::SymbolType::Func && is_body)) {
        label(asm_name(symbol.name));
      }
    }
    if (is_body) {
      const PrintedBody& printed = *ordered[body_at];
      const std::string prefix = asm_name(printed.symbol) + ".";
      label(asm_name(printed.symbol));
      for (u32 inst_index = 0; inst_index < printed.body.insts.size();
           ++inst_index) {
        const MInst& inst = printed.body.insts[inst_index];
        if (inst.label != MInst::NO_LABEL) {
          out += prefix + ".L" + std::to_string(inst.label) + ":\n";
        }
        out += "\t" +
               instruction(inst, printed.body, prefix, object,
                           printed.offset + static_cast<u64>(inst_index) * 4) +
               "\n";
      }
      out += "\t.size " + asm_name(printed.symbol) + ", .-" +
             asm_name(printed.symbol) + "\n";
    } else {
      const usize end = std::min(next, text.size());
      emit_bytes(out, std::vector<u8>(text.begin() + at, text.begin() + end));
    }
    at = next;
  }
  for (u32 section = 1; section < object.sections.size(); ++section) {
    emit_data_section(out, object, section);
  }
  return out;
}

}  // namespace codegen::direct::aarch64
