// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "codegen/direct/x86_64/printer.h"

#include <algorithm>
#include <optional>
#include <span>
#include <string>
#include <unordered_set>
#include <variant>
#include <vector>

#include "codegen/backend.h"
#include "codegen/direct/x86_64/encoder.h"
#include "codegen/direct/x86_64/isa.h"
#include "codegen/direct/x86_64/minst.h"
#include "codegen/object/elf64.h"
#include "fpag/base/numeric.h"

namespace codegen::direct::x86_64 {
namespace {

bool is_symbol(const Operand& operand);

constexpr const char* GPR64[] = {"rax", "rcx", "rdx", "rbx", "rsp", "rbp",
                                 "rsi", "rdi", "r8",  "r9",  "r10", "r11",
                                 "r12", "r13", "r14", "r15"};
constexpr const char* GPR32[] = {"eax",  "ecx",  "edx",  "ebx", "esp",  "ebp",
                                 "esi",  "edi",  "r8d",  "r9d", "r10d", "r11d",
                                 "r12d", "r13d", "r14d", "r15d"};
constexpr const char* GPR16[] = {"ax",   "cx",   "dx",   "bx",  "sp",   "bp",
                                 "si",   "di",   "r8w",  "r9w", "r10w", "r11w",
                                 "r12w", "r13w", "r14w", "r15w"};
constexpr const char* GPR8[] = {"al",   "cl",   "dl",   "bl",  "spl",  "bpl",
                                "sil",  "dil",  "r8b",  "r9b", "r10b", "r11b",
                                "r12b", "r13b", "r14b", "r15b"};

const char* width_suffix(const u8 width) {
  switch (width) {
    case 1: return "b";
    case 2: return "w";
    case 4: return "l";
    default: return "q";
  }
}

std::string reg_name(const Reg reg, const u8 width) {
  const u32 index = static_cast<u32>(reg);
  if (is_xmm(reg)) {
    return "%xmm" + std::to_string(index - GPR_COUNT);
  }
  const char* const* names = GPR64;
  if (width == 1) {
    names = GPR8;
  } else if (width == 2) {
    names = GPR16;
  } else if (width == 4) {
    names = GPR32;
  }
  return std::string("%") + names[index];
}

const char* cond_suffix(const Cond cond) {
  switch (cond) {
    case Cond::O: return "o";
    case Cond::No: return "no";
    case Cond::E: return "e";
    case Cond::Ne: return "ne";
    case Cond::L: return "l";
    case Cond::Le: return "le";
    case Cond::G: return "g";
    case Cond::Ge: return "ge";
    case Cond::B: return "b";
    case Cond::Be: return "be";
    case Cond::A: return "a";
    case Cond::Ae: return "ae";
    case Cond::S: return "s";
    case Cond::Ns: return "ns";
    case Cond::P: return "p";
    case Cond::Np: return "np";
  }
  return "";
}

std::string memory_text(const Mem& mem) {
  std::string out;
  if (mem.disp != 0) {
    out += std::to_string(mem.disp);
  }
  const auto base_reg = [&]() -> std::optional<Reg> {
    if (!mem.base.has_value()) {
      return std::nullopt;
    }
    if (const Reg* reg = std::get_if<Reg>(&*mem.base); reg != nullptr) {
      return *reg;
    }
    return std::nullopt;
  }();
  if (!base_reg.has_value()) {
    return out.empty() ? "0" : out;
  }
  out += '(' + reg_name(*base_reg, 8);
  if (mem.index.has_value()) {
    if (const Reg* index = std::get_if<Reg>(&*mem.index); index != nullptr) {
      out += ',' + reg_name(*index, 8) + "," + std::to_string(mem.scale);
    }
  }
  out += ')';
  return out;
}

// `symbol_address` is set where the encoder writes the symbol's address
// into an immediate (a mov from a SymbolRef), rather than a branch target.
std::string operand_text(const Operand& operand,
                         const Body& body,
                         const u8 width,
                         const bool symbol_address,
                         const std::string& label_prefix) {
  if (const Reg* reg = std::get_if<Reg>(&operand); reg != nullptr) {
    return reg_name(*reg, width);
  }
  if (const Imm* imm = std::get_if<Imm>(&operand); imm != nullptr) {
    return "$" + std::to_string(imm->value);
  }
  if (const Label* label = std::get_if<Label>(&operand); label != nullptr) {
    return label_prefix + ".L" + std::to_string(label->id);
  }
  if (const SymbolRef* symbol = std::get_if<SymbolRef>(&operand);
      symbol != nullptr) {
    const std::string& name = body.symbols[symbol->id];
    return symbol_address ? "$" + name : name;
  }
  if (const Mem* mem = std::get_if<Mem>(&operand); mem != nullptr) {
    return memory_text(*mem);
  }
  return "<unresolved>";
}

std::string reg_name_intel(const Reg reg, const u8 width) {
  const u32 index = static_cast<u32>(reg);
  if (is_xmm(reg)) {
    return "xmm" + std::to_string(index - GPR_COUNT);
  }
  const char* const* names = GPR64;
  if (width == 1) {
    names = GPR8;
  } else if (width == 2) {
    names = GPR16;
  } else if (width == 4) {
    names = GPR32;
  }
  return names[index];
}

const char* size_qualifier(const u8 width) {
  switch (width) {
    case 1: return "BYTE PTR ";
    case 2: return "WORD PTR ";
    case 4: return "DWORD PTR ";
    case 8: return "QWORD PTR ";
    case 16: return "XMMWORD PTR ";
    default: return "";
  }
}

std::string memory_text_intel(const Mem& mem,
                              const u8 width,
                              const bool qualify) {
  std::string inner;
  const auto base = [&]() -> std::optional<Reg> {
    if (!mem.base.has_value()) {
      return std::nullopt;
    }
    if (const Reg* reg = std::get_if<Reg>(&*mem.base); reg != nullptr) {
      return *reg;
    }
    return std::nullopt;
  }();
  if (base.has_value()) {
    inner = reg_name_intel(*base, 8);
  }
  if (mem.index.has_value()) {
    if (const Reg* index = std::get_if<Reg>(&*mem.index); index != nullptr) {
      if (!inner.empty()) {
        inner += " + ";
      }
      inner += reg_name_intel(*index, 8) + "*" + std::to_string(mem.scale);
    }
  }
  if (mem.disp != 0) {
    if (!inner.empty()) {
      inner += mem.disp > 0 ? " + " : " - ";
    }
    const i64 magnitude =
        mem.disp < 0 ? -static_cast<i64>(mem.disp) : static_cast<i64>(mem.disp);
    inner += std::to_string(magnitude);
  }
  if (inner.empty()) {
    inner = "0";
  }
  return std::string(qualify ? size_qualifier(width) : "") + "[" + inner + "]";
}

std::string operand_text_intel(const Operand& operand,
                               const Body& body,
                               const u8 width,
                               const bool symbol_address,
                               const bool qualify,
                               const std::string& label_prefix) {
  if (const Reg* reg = std::get_if<Reg>(&operand); reg != nullptr) {
    return reg_name_intel(*reg, width);
  }
  if (const Imm* imm = std::get_if<Imm>(&operand); imm != nullptr) {
    return std::to_string(imm->value);
  }
  if (const Label* label = std::get_if<Label>(&operand); label != nullptr) {
    return label_prefix + ".L" + std::to_string(label->id);
  }
  if (const SymbolRef* symbol = std::get_if<SymbolRef>(&operand);
      symbol != nullptr) {
    const std::string& name = body.symbols[symbol->id];
    return symbol_address ? "OFFSET " + name : name;
  }
  if (const Mem* mem = std::get_if<Mem>(&operand); mem != nullptr) {
    return memory_text_intel(*mem, width, qualify);
  }
  return "<unresolved>";
}

std::string instruction_text_intel(const MInst& inst,
                                   const Body& body,
                                   const std::string& label_prefix) {
  const u8 w = inst.width;
  const bool symbol_src = inst.count > 1 && is_symbol(inst.at(1));
  const auto op = [&](const u32 index, const u8 width,
                      const bool qualify = true) {
    return operand_text_intel(inst.at(index), body, width, false, qualify,
                              label_prefix);
  };
  const auto op_addr = [&](const u32 index, const u8 width) {
    return operand_text_intel(inst.at(index), body, width, true, true,
                              label_prefix);
  };

  switch (inst.op) {
    case MOp::Mov:
      return std::string(symbol_src && w == 8 ? "movabs " : "mov ") + op(0, w) +
             ", " + (symbol_src ? op_addr(1, w) : op(1, w));
    case MOp::Movzx:
    case MOp::Movsx:
      if (w == 4) {
        return std::string(inst.op == MOp::Movzx ? "mov " : "movsxd ") +
               op(0, inst.op == MOp::Movzx ? 4 : 8) + ", " + op(1, 4);
      }
      return std::string(inst.op == MOp::Movzx ? "movzx " : "movsx ") +
             op(0, 8) + ", " + op(1, w);
    case MOp::Lea: return "lea " + op(0, 8) + ", " + op(1, 8, false);
    case MOp::Add: return "add " + op(0, w) + ", " + op(1, w);
    case MOp::Sub: return "sub " + op(0, w) + ", " + op(1, w);
    case MOp::And: return "and " + op(0, w) + ", " + op(1, w);
    case MOp::Or: return "or " + op(0, w) + ", " + op(1, w);
    case MOp::Xor: return "xor " + op(0, w) + ", " + op(1, w);
    case MOp::Imul: return "imul " + op(0, w) + ", " + op(1, w);
    case MOp::Umul: return "mul " + op(0, w);
    case MOp::Idiv: return "idiv " + op(0, w);
    case MOp::Udiv: return "div " + op(0, w);
    case MOp::Shl:
    case MOp::Sar:
    case MOp::Shr: {
      const std::string count = std::holds_alternative<Reg>(inst.at(1))
                                    ? reg_name_intel(Reg::Rcx, 1)
                                    : op(1, w);
      const char* mnemonic = inst.op == MOp::Shl   ? "shl"
                             : inst.op == MOp::Sar ? "sar"
                                                   : "shr";
      return std::string(mnemonic) + " " + op(0, w) + ", " + count;
    }
    case MOp::Not: return "not " + op(0, w);
    case MOp::Neg: return "neg " + op(0, w);
    case MOp::Cmp: return "cmp " + op(0, w) + ", " + op(1, w);
    case MOp::Test: return "test " + op(0, w) + ", " + op(1, w);
    case MOp::Setcc:
      return std::string("set") + cond_suffix(inst.cond) + " " + op(0, 1);
    case MOp::Jmp: return "jmp " + op(0, 8);
    case MOp::Jcc:
      return std::string("j") + cond_suffix(inst.cond) + " " + op(0, 8);
    case MOp::Call: return "call " + op(0, 8);
    case MOp::CallReg: return "call " + op(0, 8);
    case MOp::Ret: return "ret";
    case MOp::Syscall: return "syscall";
    case MOp::Nop: return "nop";
    case MOp::Push: return "push " + op(0, 8);
    case MOp::Pop: return "pop " + op(0, 8);
    case MOp::Cqo: return "cqo";
    case MOp::RepMovsb: return "rep movsb";
    case MOp::RepStosb: return "rep stosb";
    case MOp::Movss: return "movss " + op(0, w) + ", " + op(1, w);
    case MOp::Movsd: return "movsd " + op(0, w) + ", " + op(1, w);
    case MOp::Movdqu: return "movdqu " + op(0, 16) + ", " + op(1, 16);
    case MOp::Fadd:
    case MOp::Fsub:
    case MOp::Fmul:
    case MOp::Fdiv: {
      const char* mnemonic = inst.op == MOp::Fadd   ? "add"
                             : inst.op == MOp::Fsub ? "sub"
                             : inst.op == MOp::Fmul ? "mul"
                                                    : "div";
      return std::string(mnemonic) + (w == 4 ? "ss " : "sd ") + op(0, w) +
             ", " + op(1, w);
    }
    case MOp::Fneg: return "xorpd " + op(0, 16) + ", " + op(1, 16);
    case MOp::Fcom:
      return std::string(w == 4 ? "comiss " : "comisd ") + op(0, w) + ", " +
             op(1, w);
    case MOp::CvtI2F: {
      const i64 width = inst.count > 2 ? std::get<Imm>(inst.at(2)).value : 8;
      return std::string(width == 8 ? "cvtsi2sd " : "cvtsi2ss ") + op(0, w) +
             ", " + op(1, 8);
    }
    case MOp::CvtF2I: {
      const i64 dest = inst.count > 2 ? std::get<Imm>(inst.at(2)).value : 4;
      return std::string(w == 4 ? "cvttss2si " : "cvttsd2si ") +
             op(0, static_cast<u8>(dest)) + ", " + op(1, w);
    }
    case MOp::CvtF2F:
      return std::string(w == 4 ? "cvtss2sd " : "cvtsd2ss ") + op(0, w) + ", " +
             op(1, w);
    case MOp::Ud2: return "ud2";
  }
  return "<unknown>";
}

bool is_symbol(const Operand& operand) {
  return std::holds_alternative<SymbolRef>(operand);
}

std::string instruction_text_att(const MInst& inst,
                                 const Body& body,
                                 const std::string& label_prefix) {
  const u8 w = inst.width;
  const std::string suf = width_suffix(w);
  const bool symbol_src = inst.count > 1 && is_symbol(inst.at(1));
  const auto op = [&](const u32 index, const u8 width) {
    return operand_text(inst.at(index), body, width, false, label_prefix);
  };
  const auto op_addr = [&](const u32 index, const u8 width) {
    return operand_text(inst.at(index), body, width, true, label_prefix);
  };

  switch (inst.op) {
    case MOp::Mov:
      return std::string(symbol_src && w == 8 ? "movabsq" : ("mov" + suf)) +
             " " + (symbol_src ? op_addr(1, w) : op(1, w)) + ", " + op(0, w);
    case MOp::Movzx:
    case MOp::Movsx: {
      if (w == 4) {
        // A 32-bit source has no two-byte extend form: a plain 32-bit
        // move zero-extends, and movsxd is spelled movslq.
        return std::string(inst.op == MOp::Movzx ? "movl " : "movslq ") +
               op(1, 4) + ", " + op(0, inst.op == MOp::Movzx ? 4 : 8);
      }
      const char* kind = inst.op == MOp::Movzx ? "movz" : "movs";
      return std::string(kind) + (w == 1 ? "bq " : "wq ") + op(1, w) + ", " +
             op(0, 8);
    }
    case MOp::Lea: return "leaq " + op(1, 8) + ", " + op(0, 8);
    case MOp::Add: return "add" + suf + " " + op(1, w) + ", " + op(0, w);
    case MOp::Sub: return "sub" + suf + " " + op(1, w) + ", " + op(0, w);
    case MOp::And: return "and" + suf + " " + op(1, w) + ", " + op(0, w);
    case MOp::Or: return "or" + suf + " " + op(1, w) + ", " + op(0, w);
    case MOp::Xor: return "xor" + suf + " " + op(1, w) + ", " + op(0, w);
    case MOp::Imul: return "imul" + suf + " " + op(1, w) + ", " + op(0, w);
    case MOp::Umul: return "mul" + suf + " " + op(0, w);
    case MOp::Idiv: return "idiv" + suf + " " + op(0, w);
    case MOp::Udiv: return "div" + suf + " " + op(0, w);
    case MOp::Shl:
    case MOp::Sar:
    case MOp::Shr: {
      // The encoder reads a register count from cl, whatever the
      // instruction's operand width is.
      const std::string count = std::holds_alternative<Reg>(inst.at(1))
                                    ? reg_name(Reg::Rcx, 1)
                                    : op(1, w);
      const char* mnemonic = inst.op == MOp::Shl   ? "shl"
                             : inst.op == MOp::Sar ? "sar"
                                                   : "shr";
      return std::string(mnemonic) + suf + " " + count + ", " + op(0, w);
    }
    case MOp::Not: return "not" + suf + " " + op(0, w);
    case MOp::Neg: return "neg" + suf + " " + op(0, w);
    case MOp::Cmp: return "cmp" + suf + " " + op(1, w) + ", " + op(0, w);
    case MOp::Test: return "test" + suf + " " + op(1, w) + ", " + op(0, w);
    case MOp::Setcc:
      return std::string("set") + cond_suffix(inst.cond) + " " + op(0, 1);
    case MOp::Jmp: return "jmp " + op(0, 8);
    case MOp::Jcc:
      return std::string("j") + cond_suffix(inst.cond) + " " + op(0, 8);
    case MOp::Call:
      return std::string("call ") +
             (is_symbol(inst.at(0)) ? op(0, 8) : "*" + op(0, 8));
    case MOp::CallReg: return "call *" + op(0, 8);
    case MOp::Ret: return "ret";
    case MOp::Syscall: return "syscall";
    case MOp::Nop: return "nop";
    case MOp::Push: return "pushq " + op(0, 8);
    case MOp::Pop: return "popq " + op(0, 8);
    case MOp::Cqo: return "cqo";
    case MOp::RepMovsb: return "rep movsb";
    case MOp::RepStosb: return "rep stosb";
    case MOp::Movss: return "movss " + op(1, w) + ", " + op(0, w);
    case MOp::Movsd: return "movsd " + op(1, w) + ", " + op(0, w);
    case MOp::Movdqu: return "movdqu " + op(1, 16) + ", " + op(0, 16);
    case MOp::Fadd:
    case MOp::Fsub:
    case MOp::Fmul:
    case MOp::Fdiv: {
      const char* mnemonic = inst.op == MOp::Fadd   ? "add"
                             : inst.op == MOp::Fsub ? "sub"
                             : inst.op == MOp::Fmul ? "mul"
                                                    : "div";
      return std::string(mnemonic) + (w == 4 ? "ss " : "sd ") + op(1, w) +
             ", " + op(0, w);
    }
    case MOp::Fneg: return "xorpd " + op(1, 16) + ", " + op(0, 16);
    case MOp::Fcom:
      return std::string(w == 4 ? "comiss " : "comisd ") + op(1, w) + ", " +
             op(0, w);
    case MOp::CvtI2F: {
      const i64 width = inst.count > 2 ? std::get<Imm>(inst.at(2)).value : 8;
      return std::string(width == 8 ? "cvtsi2sd " : "cvtsi2ss ") + op(1, 8) +
             ", " + op(0, w);
    }
    case MOp::CvtF2I: {
      const i64 dest = inst.count > 2 ? std::get<Imm>(inst.at(2)).value : 4;
      return std::string(w == 4 ? "cvttss2si " : "cvttsd2si ") + op(1, w) +
             ", " + op(0, static_cast<u8>(dest));
    }
    case MOp::CvtF2F:
      return std::string(w == 4 ? "cvtss2sd " : "cvtsd2ss ") + op(1, w) + ", " +
             op(0, w);
    case MOp::Ud2: return "ud2";
  }
  return "<unknown>";
}

std::string instruction_text(const MInst& inst,
                             const Body& body,
                             const std::string& label_prefix,
                             const codegen::AsmSyntax syntax) {
  return syntax == codegen::AsmSyntax::Intel
             ? instruction_text_intel(inst, body, label_prefix)
             : instruction_text_att(inst, body, label_prefix);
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

// Emit a span of section bytes. Slots the object relocated are written
// as symbolic expressions so a printed source assembles to the same
// bytes as the object; the other bytes are emitted literally.
void emit_bytes_with_relocations(std::string& out,
                                 const object::Object& object,
                                 const u32 section_index,
                                 const usize begin,
                                 const usize end) {
  std::vector<const object::Relocation*> relocs;
  for (const object::Relocation& reloc : object.relocations) {
    if (reloc.section == section_index && reloc.offset >= begin &&
        reloc.offset < end) {
      relocs.push_back(&reloc);
    }
  }
  std::sort(relocs.begin(), relocs.end(),
            [](const object::Relocation* a, const object::Relocation* b) {
              return a->offset < b->offset;
            });
  const auto& bytes = object.sections[section_index].bytes;
  usize at = begin;
  for (const object::Relocation* reloc : relocs) {
    if (reloc->offset > at) {
      emit_bytes(out, std::vector<u8>(bytes.begin() + at,
                                      bytes.begin() + reloc->offset));
    }
    if (reloc->type == R_X86_64_64) {
      out += "\t.quad " + reloc->symbol;
      if (reloc->addend > 0) {
        out += " + " + std::to_string(reloc->addend);
      } else if (reloc->addend < 0) {
        out += " - " + std::to_string(-reloc->addend);
      }
      out += '\n';
    } else {
      emit_bytes(out, std::vector<u8>(bytes.begin() + reloc->offset,
                                      bytes.begin() + reloc->offset + 8));
    }
    at = reloc->offset + 8;
  }
  if (at < end) {
    emit_bytes(out, std::vector<u8>(bytes.begin() + at, bytes.begin() + end));
  }
}

void emit_data_section(std::string& out,
                       const object::Object& object,
                       const u32 section_index) {
  const object::Section& section = object.sections[section_index];
  out += "\t.section " + section.name + ",\"" + (section.write ? "aw" : "a") +
         "\",@progbits\n";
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
      emit_bytes_with_relocations(out, object, section_index, at, end);
      at = end;
    }
    if (symbol->bind == object::SymbolBind::Global) {
      out += "\t.globl " + symbol->name + "\n";
    }
    out += "\t.type " + symbol->name + ",@object\n";
    out += symbol->name + ":\n";
  }
  emit_bytes_with_relocations(out, object, section_index, at,
                              section.bytes.size());
}

}  // namespace

std::string print_assembly(const object::Object& object,
                           std::span<const PrintedBody> bodies,
                           const codegen::AsmSyntax syntax) {
  std::string out;
  if (syntax == codegen::AsmSyntax::Intel) {
    out += "\t.intel_syntax noprefix\n";
  }
  out += "\t.text\n";
  out += "\t.section .text,\"ax\",@progbits\n";
  out += "\t.balign 16\n";

  for (const object::Symbol& symbol : object.symbols) {
    if (symbol.section != 0) {
      continue;
    }
    if (symbol.bind == object::SymbolBind::Global) {
      out += "\t.globl " + symbol.name + "\n";
    }
    if (symbol.type == object::SymbolType::Func) {
      out += "\t.type " + symbol.name + ",@function\n";
    }
  }

  // The text section carries both instructions and data: the backtrace
  // tables follow the bodies. Walk it by offset so the data symbols get
  // labels too, and print a body's instructions where its bytes begin.
  const std::vector<u8>& text_bytes = object.sections[0].bytes;
  std::vector<const PrintedBody*> ordered;
  ordered.reserve(bodies.size());
  for (const PrintedBody& printed : bodies) {
    ordered.push_back(&printed);
  }
  std::sort(ordered.begin(), ordered.end(),
            [](const PrintedBody* a, const PrintedBody* b) {
              return a->offset < b->offset;
            });
  std::unordered_set<std::string> emitted_labels;
  const auto label = [&](const std::string& name) {
    if (emitted_labels.insert(name).second) {
      out += name + ":\n";
    }
  };
  usize body_at = 0;
  usize at = 0;
  while (at < text_bytes.size()) {
    usize next = text_bytes.size();
    for (const object::Symbol& symbol : object.symbols) {
      if (symbol.section == 0 && symbol.offset > at && symbol.offset < next) {
        next = static_cast<usize>(symbol.offset);
      }
    }
    while (body_at < ordered.size() && ordered[body_at]->offset < at) {
      ++body_at;
    }
    if (body_at < ordered.size() && ordered[body_at]->offset == at) {
      next = std::min(next, static_cast<usize>(ordered[body_at]->offset +
                                               ordered[body_at]->size));
    }
    // A label at this offset belongs to a body only when the body's
    // instructions are what follow; data symbols get a plain label.
    bool is_body = body_at < ordered.size() && ordered[body_at]->offset == at;
    for (const object::Symbol& symbol : object.symbols) {
      if (symbol.section != 0 || symbol.offset != at) {
        continue;
      }
      if (symbol.type == object::SymbolType::Func && is_body) {
        continue;
      }
      label(symbol.name);
    }
    if (is_body) {
      const PrintedBody& printed = *ordered[body_at];
      const std::string label_prefix = printed.symbol + ".";
      label(printed.symbol);
      for (const std::string& alias : printed.aliases) {
        label(alias);
      }
      for (const MInst& inst : printed.body.insts) {
        if (inst.label != MInst::NO_LABEL) {
          out += label_prefix + ".L" + std::to_string(inst.label) + ":\n";
        }
        out += "\t" +
               instruction_text(inst, printed.body, label_prefix, syntax) +
               "\n";
      }
      out += "\t.size " + printed.symbol + ", .-" + printed.symbol + "\n";
      at = next;
      ++body_at;
      continue;
    }
    emit_bytes_with_relocations(out, object, 0, at, next);
    at = next;
  }

  for (u32 section = 1; section < object.sections.size(); ++section) {
    emit_data_section(out, object, section);
  }
  return out;
}

}  // namespace codegen::direct::x86_64
