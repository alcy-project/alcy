// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include "fpag/base/numeric.h"

namespace codegen::direct::aarch64 {

constexpr u8 GPR_COUNT = 32;

// One register file in numeric order: x0-x30 then v0-v31. Register 31
// spells the stack pointer where an instruction reads a base or an
// add/sub immediate, and the zero register everywhere else; the two
// aliases below name the intent at each site and the encoder writes
// the same field either way. The ABI names are aliases; the encoder
// only reads the number.
enum class Reg : u8 {
  X0 = 0,
  X1,
  X2,
  X3,
  X4,
  X5,
  X6,
  X7,
  X8,
  X9,
  X10,
  X11,
  X12,
  X13,
  X14,
  X15,
  X16,
  X17,
  X18,
  X19,
  X20,
  X21,
  X22,
  X23,
  X24,
  X25,
  X26,
  X27,
  X28,
  X29,
  X30,
  X31,
  V0 = 32,
  V1,
  V2,
  V3,
  V4,
  V5,
  V6,
  V7,
  V8,
  V9,
  V10,
  V11,
  V12,
  V13,
  V14,
  V15,
  V16,
  V17,
  V18,
  V19,
  V20,
  V21,
  V22,
  V23,
  V24,
  V25,
  V26,
  V27,
  V28,
  V29,
  V30,
  V31,
};

constexpr bool is_fpr(const Reg reg) {
  return static_cast<u8>(reg) >= GPR_COUNT;
}

constexpr u8 reg_code(const Reg reg) {
  return static_cast<u8>(reg) % GPR_COUNT;
}

// The AAPCS64 names. x0-x7 carry integer arguments and x0/x1 the
// answer; x8 carries the indirect-result pointer; x29 is the frame
// pointer and x30 the link register; x19-x28 survive a call. x16/x17
// are the intra-frame scratch the platform reserves for itself, so
// allocation keeps off them except where a sequence needs one
// register for exactly one instruction.
constexpr Reg ZERO = Reg::X31;
constexpr Reg SP = Reg::X31;
constexpr Reg IP0 = Reg::X16;
constexpr Reg IP1 = Reg::X17;
constexpr Reg FP = Reg::X29;
constexpr Reg LR = Reg::X30;

constexpr Reg ARG_REGS[] = {Reg::X0, Reg::X1, Reg::X2, Reg::X3,
                            Reg::X4, Reg::X5, Reg::X6, Reg::X7};
constexpr u8 ARG_REG_COUNT = 8;
constexpr Reg SRET_REG = Reg::X8;

// The argument aliases the selector and runtime spell.
constexpr Reg A0 = Reg::X0;
constexpr Reg A1 = Reg::X1;
constexpr Reg A2 = Reg::X2;
constexpr Reg A3 = Reg::X3;
constexpr Reg A4 = Reg::X4;
constexpr Reg A5 = Reg::X5;
constexpr Reg A6 = Reg::X6;
constexpr Reg A7 = Reg::X7;

// The intra-body scratch the selector borrows for sequences longer
// than one instruction. x9-x15 are caller-saved and outside the
// argument range; the allocator's per-instruction pool shares them,
// which is safe because every selector sequence ends before the next
// instruction's operands are resolved.
constexpr Reg T0 = Reg::X9;
constexpr Reg T1 = Reg::X10;
constexpr Reg T2 = Reg::X11;
constexpr Reg T3 = Reg::X12;

constexpr Reg ARG_FREGS[] = {Reg::V0, Reg::V1, Reg::V2, Reg::V3,
                             Reg::V4, Reg::V5, Reg::V6, Reg::V7};
constexpr u8 ARG_FREG_COUNT = 8;

// Whether `value` rides an add/sub immediate directly, in the plain
// 12-bit form or shifted left twelve.
constexpr bool fits_add_imm(const i64 value) {
  return (value >= 0 && value <= 4095) ||
         (value >= 0 && (value & 4095) == 0 && (value >> 12) <= 4095);
}

// The ARM bitmask immediate: `value` as one rotated run of ones
// replicated to 64 bits, which is the only shape a logical immediate
// encodes. On success `encoding` holds the N:imms:immr fields the
// instruction carries. All-zero and all-ones patterns never encode.
constexpr bool encode_logical_imm(const u64 value, u32& encoding) {
  constexpr u32 SIZES[] = {64, 32, 16, 8, 4, 2};
  for (const u32 esize : SIZES) {
    const u64 mask = esize == 64 ? ~0ull : ((1ull << esize) - 1);
    const u64 elem = value & mask;
    bool tiles = true;
    for (u32 shift = esize; shift < 64; shift += esize) {
      if ((value >> shift & mask) != elem) {
        tiles = false;
        break;
      }
    }
    if (!tiles) {
      continue;
    }
    u32 ones = 0;
    for (u32 i = 0; i < esize; ++i) {
      ones += static_cast<u32>((elem >> i) & 1);
    }
    if (ones == 0 || ones == esize) {
      continue;
    }
    const u64 low = (ones == 64) ? ~0ull : ((1ull << ones) - 1);
    for (u32 rot = 0; rot < esize; ++rot) {
      // Rotate left by `rot`: reaching the low run of ones from here
      // means `elem` is that run rotated right by `rot`, which is the
      // immr the encoding carries.
      const u64 rotated =
          rot == 0 ? elem : (((elem << rot) | (elem >> (esize - rot))) & mask);
      if (rotated == low) {
        const u32 s = ones - 1;
        const u32 n = esize == 64 ? 1 : 0;
        u32 imms = s;
        if (esize < 64) {
          // len = log2(esize): the encoding sets the bit just above
          // the S field and clears everything higher (N stays 0).
          u32 len = 0;
          for (u32 e = esize; e > 1; e >>= 1) {
            ++len;
          }
          imms = (1u << len) | s;
        }
        encoding = (n << 22) | (rot << 16) | (imms << 10);
        return true;
      }
    }
  }
  return false;
}

}  // namespace codegen::direct::aarch64
