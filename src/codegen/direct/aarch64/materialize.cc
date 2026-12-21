// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "codegen/direct/aarch64/materialize.h"

#include <bit>
#include <cstdint>
#include <vector>

#include "codegen/direct/aarch64/isa.h"
#include "codegen/direct/aarch64/minst.h"

namespace codegen::direct::aarch64 {

void emit_materialize(std::vector<MInst>& insts,
                      const Reg dst,
                      const i64 value) {
  if (fits_add_imm(value)) {
    insts.push_back(make_inst(MOp::Addi, 8, Operand{dst}, Operand{ZERO},
                              Operand{Imm{value}}));
    return;
  }
  if (value != INT64_MIN && fits_add_imm(-value)) {
    insts.push_back(make_inst(MOp::Subi, 8, Operand{dst}, Operand{ZERO},
                              Operand{Imm{-value}}));
    return;
  }
  const u64 bits = static_cast<u64>(value);
  if ((bits >> 16) == 0) {
    insts.push_back(make_inst(MOp::Movz, 8, Operand{dst},
                              Operand{Imm{static_cast<i64>(bits & 0xffffu)}},
                              Operand{Imm{0}}));
    return;
  }
  if ((~bits >> 16) == 0) {
    insts.push_back(make_inst(MOp::Movn, 8, Operand{dst},
                              Operand{Imm{static_cast<i64>(~bits & 0xffffu)}},
                              Operand{Imm{0}}));
    return;
  }
  u32 low = 0;
  while (((bits >> (low * 16)) & 0xffffu) == 0) {
    ++low;
  }
  insts.push_back(
      make_inst(MOp::Movz, 8, Operand{dst},
                Operand{Imm{static_cast<i64>((bits >> (low * 16)) & 0xffffu)}},
                Operand{Imm{static_cast<i64>(low * 16)}}));
  for (u32 chunk = low + 1; chunk < 4; ++chunk) {
    const u64 part = (bits >> (chunk * 16)) & 0xffffu;
    if (part == 0) {
      continue;
    }
    insts.push_back(make_inst(MOp::Movk, 8, Operand{dst},
                              Operand{Imm{static_cast<i64>(part)}},
                              Operand{Imm{static_cast<i64>(chunk * 16)}}));
  }
}

void emit_materialize(Body& body, const Reg dst, const i64 value) {
  emit_materialize(body.insts, dst, value);
}

bool fmov_imm8_f32(const f32 value, u8& encoding) {
  const u32 bits = std::bit_cast<u32>(value);
  const u32 exp = (bits >> 23) & 0xff;
  const u32 frac = bits & 0x7fffffu;
  if (exp == 0 || exp == 0xff || (frac & 0xffffu) != 0) {
    return false;
  }
  const i32 e = static_cast<i32>(exp) - 127;
  if (e < -3 || e > 4) {
    return false;
  }
  encoding =
      static_cast<u8>(((bits >> 24) & 0x80u) |
                      (static_cast<u32>(e + 7) & 7u) << 4 | (frac >> 19));
  return true;
}

bool fmov_imm8_f64(const f64 value, u8& encoding) {
  const u64 bits = std::bit_cast<u64>(value);
  const u64 exp = (bits >> 52) & 0x7ffu;
  const u64 frac = bits & 0xfffffffffffffull;
  if (exp == 0 || exp == 0x7ffu || (frac & 0xfffffffffffu) != 0) {
    return false;
  }
  const i64 e = static_cast<i64>(exp) - 1023;
  if (e < -3 || e > 4) {
    return false;
  }
  encoding =
      static_cast<u8>(((bits >> 56) & 0x80u) |
                      (static_cast<u32>(e + 7) & 7u) << 4 | (frac >> 48));
  return true;
}

}  // namespace codegen::direct::aarch64
