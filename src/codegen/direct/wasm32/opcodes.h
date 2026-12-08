// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include "codegen/direct/wasm32/writer.h"
#include "fpag/base/numeric.h"

namespace codegen::direct::wasm32 {

// The binary format's opcode bytes, named where the emitter spells them.
// One list for every translation unit that writes instructions.
namespace op {

constexpr u8 OP_UNREACHABLE = 0x00;
constexpr u8 OP_BLOCK = 0x02;
constexpr u8 OP_LOOP = 0x03;
constexpr u8 OP_IF = 0x04;
constexpr u8 OP_ELSE = 0x05;
constexpr u8 OP_END = 0x0B;
constexpr u8 OP_BR = 0x0C;
constexpr u8 OP_BR_IF = 0x0D;
constexpr u8 OP_BR_TABLE = 0x0E;
constexpr u8 OP_RETURN = 0x0F;
constexpr u8 OP_CALL = 0x10;
constexpr u8 OP_CALL_INDIRECT = 0x11;
constexpr u8 OP_DROP = 0x1A;
constexpr u8 OP_SELECT = 0x1B;
constexpr u8 OP_LOCAL_GET = 0x20;
constexpr u8 OP_LOCAL_SET = 0x21;
constexpr u8 OP_GLOBAL_GET = 0x23;
constexpr u8 OP_GLOBAL_SET = 0x24;
constexpr u8 OP_I32_LOAD = 0x28;
constexpr u8 OP_I32_STORE = 0x36;
constexpr u8 OP_I32_LOAD8_U = 0x2D;
constexpr u8 OP_I32_STORE8 = 0x3A;
constexpr u8 OP_MEMORY_SIZE = 0x3F;
constexpr u8 OP_MEMORY_GROW = 0x40;
constexpr u8 OP_I32_CONST = 0x41;
constexpr u8 OP_I64_CONST = 0x42;
constexpr u8 OP_F32_CONST = 0x43;
constexpr u8 OP_F64_CONST = 0x44;
constexpr u8 OP_I32_EQZ = 0x45;
constexpr u8 OP_I32_EQ = 0x46;
constexpr u8 OP_I32_GT_U = 0x4B;
constexpr u8 OP_I32_LE_S = 0x4C;
constexpr u8 OP_I32_GE_U = 0x4F;
constexpr u8 OP_I64_EQ = 0x51;
constexpr u8 OP_I32_ADD = 0x6A;
constexpr u8 OP_I32_SUB = 0x6B;
constexpr u8 OP_I32_MUL = 0x6C;
constexpr u8 OP_I32_AND = 0x71;
constexpr u8 OP_I32_SHL = 0x74;
constexpr u8 OP_I32_SHR_U = 0x76;
constexpr u8 OP_I64_EXTEND_I32_S = 0xAC;

// The body of a `loop` or `block` with no parameters and no results.
constexpr u8 OP_BLOCK_VOID = 0x40;

}  // namespace op

// memory.copy, the bulk byte copy: destination, source, and length on
// the stack.
inline constexpr u8 MEMORY_COPY[4] = {0xFC, 0x0A, 0x00, 0x00};

// memory.fill, the bulk byte fill: destination, byte, and length on the
// stack. The encoding carries one memory index, memory.copy's two.
inline constexpr u8 MEMORY_FILL[3] = {0xFC, 0x0B, 0x00};

// The saturating float-to-integer conversions, each the 0xFC prefix and
// its sub-opcode. A cast answers one value on both backends: NaN becomes
// zero and a value past the destination takes its end, where the
// trapping form the emitter used to write and LLVM's undefined fptosi
// answered differently. Indexed by wide destination, wide source, and
// signedness.
inline constexpr u8 TRUNC_SAT[8][2] = {
    {0xFC, 0x00},  // i32.trunc_sat_f32_s
    {0xFC, 0x01},  // i32.trunc_sat_f32_u
    {0xFC, 0x02},  // i32.trunc_sat_f64_s
    {0xFC, 0x03},  // i32.trunc_sat_f64_u
    {0xFC, 0x04},  // i64.trunc_sat_f32_s
    {0xFC, 0x05},  // i64.trunc_sat_f32_u
    {0xFC, 0x06},  // i64.trunc_sat_f64_s
    {0xFC, 0x07},  // i64.trunc_sat_f64_u
};

// The loads and stores the emitter writes by hand, in the runtime and
// in the instruction emitters' word loops alike.
inline void i32_load(BinaryWriter& out, u32 align_log2, u32 offset) {
  out.byte(op::OP_I32_LOAD);
  out.u32_leb(align_log2);
  out.u32_leb(offset);
}

inline void i32_store(BinaryWriter& out, u32 align_log2, u32 offset) {
  out.byte(op::OP_I32_STORE);
  out.u32_leb(align_log2);
  out.u32_leb(offset);
}

inline void i32_load8_u(BinaryWriter& out, u32 align_log2, u32 offset) {
  out.byte(op::OP_I32_LOAD8_U);
  out.u32_leb(align_log2);
  out.u32_leb(offset);
}

inline void i32_store8(BinaryWriter& out, u32 align_log2, u32 offset) {
  out.byte(op::OP_I32_STORE8);
  out.u32_leb(align_log2);
  out.u32_leb(offset);
}

}  // namespace codegen::direct::wasm32
