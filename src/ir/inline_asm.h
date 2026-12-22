// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <span>
#include <string_view>

#include "fpag/base/numeric.h"
#include "fpag/str/string_pool_id.h"
#include "ir/common.h"

namespace ir {

// What an inline asm operand does with a register.
enum class InlineAsmOperandKind : u8 {
  // A value the template reads.
  In,
  // A register the template writes; nothing about the input reaches it.
  Out,
  // Read-modify-write, one register for both directions.
  InOut,
};

struct InlineAsmOperand {
  InlineAsmOperandKind kind = InlineAsmOperandKind::In;
  // Index into the string pool naming the register, e.g. "rax".
  str::StringPoolId reg = str::INVALID_STRING_POOL_ID;
};

// The register names an asm block may bind, with the operand width the
// register accepts and the architectures it exists on. The frontend
// accepts any entry; each backend accepts the entries of its own arch
// and refuses the rest.
inline constexpr u8 ASM_ARCH_X86_64 = 1 << 0;
inline constexpr u8 ASM_ARCH_RISCV64 = 1 << 1;
inline constexpr u8 ASM_ARCH_AARCH64 = 1 << 2;

struct AsmRegister {
  std::string_view name;
  u8 bits = 64;
  u8 arch = 0;
};

inline constexpr AsmRegister ASM_REGISTERS[] = {
    {"rax", 64, ASM_ARCH_X86_64},
    {"rcx", 64, ASM_ARCH_X86_64},
    {"rdx", 64, ASM_ARCH_X86_64},
    {"rbx", 64, ASM_ARCH_X86_64},
    {"rsp", 64, ASM_ARCH_X86_64},
    {"rbp", 64, ASM_ARCH_X86_64},
    {"rsi", 64, ASM_ARCH_X86_64},
    {"rdi", 64, ASM_ARCH_X86_64},
    {"r8", 64, ASM_ARCH_X86_64},
    {"r9", 64, ASM_ARCH_X86_64},
    {"r10", 64, ASM_ARCH_X86_64},
    {"r11", 64, ASM_ARCH_X86_64},
    {"r12", 64, ASM_ARCH_X86_64},
    {"r13", 64, ASM_ARCH_X86_64},
    {"r14", 64, ASM_ARCH_X86_64},
    {"r15", 64, ASM_ARCH_X86_64},
    // RV64I names; the w-suffixed 32-bit forms are not accepted: an
    // operand is a full-width integer or it is not accepted.
    {"zero", 64, ASM_ARCH_RISCV64},
    {"ra", 64, ASM_ARCH_RISCV64},
    {"sp", 64, ASM_ARCH_RISCV64},
    {"gp", 64, ASM_ARCH_RISCV64},
    {"tp", 64, ASM_ARCH_RISCV64},
    {"t0", 64, ASM_ARCH_RISCV64},
    {"t1", 64, ASM_ARCH_RISCV64},
    {"t2", 64, ASM_ARCH_RISCV64},
    {"t3", 64, ASM_ARCH_RISCV64},
    {"t4", 64, ASM_ARCH_RISCV64},
    {"t5", 64, ASM_ARCH_RISCV64},
    {"t6", 64, ASM_ARCH_RISCV64},
    {"s0", 64, ASM_ARCH_RISCV64},
    {"s1", 64, ASM_ARCH_RISCV64},
    {"s2", 64, ASM_ARCH_RISCV64},
    {"s3", 64, ASM_ARCH_RISCV64},
    {"s4", 64, ASM_ARCH_RISCV64},
    {"s5", 64, ASM_ARCH_RISCV64},
    {"s6", 64, ASM_ARCH_RISCV64},
    {"s7", 64, ASM_ARCH_RISCV64},
    {"s8", 64, ASM_ARCH_RISCV64},
    {"s9", 64, ASM_ARCH_RISCV64},
    {"s10", 64, ASM_ARCH_RISCV64},
    {"s11", 64, ASM_ARCH_RISCV64},
    {"a0", 64, ASM_ARCH_RISCV64},
    {"a1", 64, ASM_ARCH_RISCV64},
    {"a2", 64, ASM_ARCH_RISCV64},
    {"a3", 64, ASM_ARCH_RISCV64},
    {"a4", 64, ASM_ARCH_RISCV64},
    {"a5", 64, ASM_ARCH_RISCV64},
    {"a6", 64, ASM_ARCH_RISCV64},
    {"a7", 64, ASM_ARCH_RISCV64},
    // The x-numbered aliases for the same registers.
    {"x0", 64, ASM_ARCH_RISCV64},
    {"x1", 64, ASM_ARCH_RISCV64},
    {"x2", 64, ASM_ARCH_RISCV64},
    {"x3", 64, ASM_ARCH_RISCV64},
    {"x4", 64, ASM_ARCH_RISCV64},
    {"x5", 64, ASM_ARCH_RISCV64},
    {"x6", 64, ASM_ARCH_RISCV64},
    {"x7", 64, ASM_ARCH_RISCV64},
    {"x8", 64, ASM_ARCH_RISCV64},
    {"x9", 64, ASM_ARCH_RISCV64},
    {"x10", 64, ASM_ARCH_RISCV64},
    {"x11", 64, ASM_ARCH_RISCV64},
    {"x12", 64, ASM_ARCH_RISCV64},
    {"x13", 64, ASM_ARCH_RISCV64},
    {"x14", 64, ASM_ARCH_RISCV64},
    {"x15", 64, ASM_ARCH_RISCV64},
    {"x16", 64, ASM_ARCH_RISCV64},
    {"x17", 64, ASM_ARCH_RISCV64},
    {"x18", 64, ASM_ARCH_RISCV64},
    {"x19", 64, ASM_ARCH_RISCV64},
    {"x20", 64, ASM_ARCH_RISCV64},
    {"x21", 64, ASM_ARCH_RISCV64},
    {"x22", 64, ASM_ARCH_RISCV64},
    {"x23", 64, ASM_ARCH_RISCV64},
    {"x24", 64, ASM_ARCH_RISCV64},
    {"x25", 64, ASM_ARCH_RISCV64},
    {"x26", 64, ASM_ARCH_RISCV64},
    {"x27", 64, ASM_ARCH_RISCV64},
    {"x28", 64, ASM_ARCH_RISCV64},
    {"x29", 64, ASM_ARCH_RISCV64},
    {"x30", 64, ASM_ARCH_RISCV64},
    {"x31", 64, ASM_ARCH_RISCV64},
    // AArch64: the x-numbered general registers and the stack pointer.
    // The w-suffixed forms are not accepted, as on the other targets:
    // an operand is a full-width integer or it is not accepted.
    {"sp", 64, ASM_ARCH_AARCH64},
    {"x0", 64, ASM_ARCH_AARCH64},
    {"x1", 64, ASM_ARCH_AARCH64},
    {"x2", 64, ASM_ARCH_AARCH64},
    {"x3", 64, ASM_ARCH_AARCH64},
    {"x4", 64, ASM_ARCH_AARCH64},
    {"x5", 64, ASM_ARCH_AARCH64},
    {"x6", 64, ASM_ARCH_AARCH64},
    {"x7", 64, ASM_ARCH_AARCH64},
    {"x8", 64, ASM_ARCH_AARCH64},
    {"x9", 64, ASM_ARCH_AARCH64},
    {"x10", 64, ASM_ARCH_AARCH64},
    {"x11", 64, ASM_ARCH_AARCH64},
    {"x12", 64, ASM_ARCH_AARCH64},
    {"x13", 64, ASM_ARCH_AARCH64},
    {"x14", 64, ASM_ARCH_AARCH64},
    {"x15", 64, ASM_ARCH_AARCH64},
    {"x16", 64, ASM_ARCH_AARCH64},
    {"x17", 64, ASM_ARCH_AARCH64},
    {"x18", 64, ASM_ARCH_AARCH64},
    {"x19", 64, ASM_ARCH_AARCH64},
    {"x20", 64, ASM_ARCH_AARCH64},
    {"x21", 64, ASM_ARCH_AARCH64},
    {"x22", 64, ASM_ARCH_AARCH64},
    {"x23", 64, ASM_ARCH_AARCH64},
    {"x24", 64, ASM_ARCH_AARCH64},
    {"x25", 64, ASM_ARCH_AARCH64},
    {"x26", 64, ASM_ARCH_AARCH64},
    {"x27", 64, ASM_ARCH_AARCH64},
    {"x28", 64, ASM_ARCH_AARCH64},
    {"x29", 64, ASM_ARCH_AARCH64},
    {"x30", 64, ASM_ARCH_AARCH64},
};

// The row for `name`, or null when the name is not a register the set
// knows. Matching is exact: the names are lowercase and case sensitive.
inline const AsmRegister* find_asm_register(std::string_view name) {
  for (const AsmRegister& register_name : ASM_REGISTERS) {
    if (register_name.name == name) {
      return &register_name;
    }
  }
  return nullptr;
}

// The row for `name` on one architecture, or null when that target has
// no register by the name. Names repeat across architectures (x8 is
// s0 on riscv64 and x8 on aarch64), so the lowering asks with the bit.
inline const AsmRegister* find_asm_register_for(std::string_view name,
                                                const u8 arch_bit) {
  for (const AsmRegister& register_name : ASM_REGISTERS) {
    if (register_name.name == name && (register_name.arch & arch_bit) != 0) {
      return &register_name;
    }
  }
  return nullptr;
}

// One clobber row: the shared "memory" token or a register name.
struct InlineAsmClobber {
  str::StringPoolId name = str::INVALID_STRING_POOL_ID;
};

// One inline asm site: the template and where each operand list lives.
// The operands and clobbers keep their rows consecutive in the operand
// and clobber tables, head and count carried here, so copying a table
// keeps one block per site and the map stays a table index shift.
struct InlineAsm {
  // The template, unescaped, as written at the site.
  str::StringPoolId templ = str::INVALID_STRING_POOL_ID;
  InlineAsmOperandIdxRange operands;
  InlineAsmClobberIdxRange clobbers;
};

}  // namespace ir
