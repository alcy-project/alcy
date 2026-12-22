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
  const u64 bits = static_cast<u64>(value);
  // A negative constant is the bitwise negation of a positive one, so
  // the lead instruction is a movn over the lowest chunk of the
  // complement; movn fills everything else with ones, and movk then
  // patches every chunk that is not already that fill (zero chunks
  // included). A positive constant mirrors this with movz: its fill
  // is zero.
  const u64 fill = value < 0 ? 0xffffu : 0u;
  const u64 lead_bits = value < 0 ? ~bits : bits;
  i32 lead = -1;
  for (u32 chunk = 0; chunk < 4; ++chunk) {
    if (((lead_bits >> (chunk * 16)) & 0xffffu) != 0) {
      lead = static_cast<i32>(chunk);
      break;
    }
  }
  if (lead < 0) {
    // All zero (value == 0) or all ones (value == -1).
    insts.push_back(make_inst(value < 0 ? MOp::Movn : MOp::Movz, 8,
                              Operand{dst}, Operand{Imm{0}}, Operand{Imm{0}}));
    return;
  }
  const u32 lead_shift = static_cast<u32>(lead) * 16;
  const u16 lead_value = static_cast<u16>((lead_bits >> lead_shift) & 0xffffu);
  insts.push_back(make_inst(value < 0 ? MOp::Movn : MOp::Movz, 8, Operand{dst},
                            Operand{Imm{lead_value}},
                            Operand{Imm{lead_shift}}));
  for (u32 chunk = static_cast<u32>(lead) + 1; chunk < 4; ++chunk) {
    const u64 part = (bits >> (chunk * 16)) & 0xffffu;
    if (part == fill) {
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
