// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <cstdint>
#include <vector>

#include "codegen/direct/aarch64/encoder.h"
#include "codegen/direct/aarch64/isa.h"
#include "codegen/direct/aarch64/materialize.h"
#include "codegen/direct/aarch64/minst.h"
#include "doctest/doctest.h"
#include "fpag/base/numeric.h"

namespace codegen::direct::aarch64 {
namespace {

u32 word_of(const MInst& inst) {
  Body body;
  body.insts.push_back(inst);
  const Encoded encoded = encode(body);
  CHECK(encoded.bytes.size() == 4);
  return static_cast<u32>(encoded.bytes[0]) |
         static_cast<u32>(encoded.bytes[1]) << 8 |
         static_cast<u32>(encoded.bytes[2]) << 16 |
         static_cast<u32>(encoded.bytes[3]) << 24;
}

Operand mem_x(const Reg base, const i32 disp) {
  return Operand{Mem{.base = RegRef{base}, .disp = disp}};
}

// Every word below is the assembler's own encoding of the same
// instruction (clang --target=aarch64), so a base-field slip in the
// encoder shows up here before it shows up under qemu.

TEST_CASE("add and subtract immediates ride the 12-bit forms") {
  CHECK(word_of(make_inst(MOp::Addi, 8, Operand{Reg::X0}, Operand{Reg::X1},
                          Operand{Imm{0x123}})) == 0x91048c20u);
  CHECK(word_of(make_inst(MOp::Addi, 8, Operand{Reg::X0}, Operand{Reg::X1},
                          Operand{Imm{0x1000}})) == 0x91400420u);
  CHECK(word_of(make_inst(MOp::Subi, 8, Operand{Reg::X2}, Operand{Reg::X3},
                          Operand{Imm{5}})) == 0xd1001462u);
  CHECK(word_of(make_inst(MOp::Cmp, 8, Operand{Reg::X6}, Operand{Imm{9}})) ==
        0xf10024dfu);
}

TEST_CASE("register arithmetic and logicals") {
  CHECK(word_of(make_inst(MOp::Add, 8, Operand{Reg::X7}, Operand{Reg::X8},
                          Operand{Reg::X9})) == 0x8b090107u);
  CHECK(word_of(make_inst(MOp::Sub, 8, Operand{Reg::X10}, Operand{Reg::X11},
                          Operand{Reg::X12})) == 0xcb0c016au);
  CHECK(word_of(make_inst(MOp::And, 8, Operand{Reg::X0}, Operand{Reg::X1},
                          Operand{Reg::X2})) == 0x8a020020u);
  CHECK(word_of(make_inst(MOp::Or, 8, Operand{Reg::X3}, Operand{Reg::X4},
                          Operand{Reg::X5})) == 0xaa050083u);
  CHECK(word_of(make_inst(MOp::Eor, 8, Operand{Reg::X6}, Operand{Reg::X7},
                          Operand{Reg::X8})) == 0xca0800e6u);
  CHECK(word_of(make_inst(MOp::Tst, 8, Operand{Reg::X10}, Operand{Reg::X11})) ==
        0xea0b015fu);
}

TEST_CASE("logical immediates use the bitmask encoding") {
  CHECK(word_of(make_inst(MOp::Andi, 8, Operand{Reg::X15}, Operand{Reg::X16},
                          Operand{Imm{255}})) == 0x92401e0fu);
  CHECK(word_of(make_inst(MOp::Ori, 8, Operand{Reg::X17}, Operand{Reg::X18},
                          Operand{Imm{65280}})) == 0xb2781e51u);
  CHECK(word_of(make_inst(MOp::Tst, 8, Operand{Reg::X22}, Operand{Imm{255}})) ==
        0xf2401edfu);
  u32 encoding = 0;
  CHECK(encode_logical_imm(0xffu, encoding));
  CHECK(encoding == 0x401c00u);
  CHECK(encode_logical_imm(0x0101010101010101ull, encoding));
  CHECK(encoding == 0x2000u);
  CHECK(!encode_logical_imm(0u, encoding));
  CHECK(!encode_logical_imm(~0ull, encoding));
  CHECK(!encode_logical_imm(0x123456789ull, encoding));
}

TEST_CASE("multiply divide and variable shifts") {
  CHECK(word_of(make_inst(MOp::Mul, 8, Operand{Reg::X13}, Operand{Reg::X14},
                          Operand{Reg::X15})) == 0x9b0f7dcdu);
  CHECK(word_of(make_inst(MOp::Umulh, 8, Operand{Reg::X16}, Operand{Reg::X17},
                          Operand{Reg::X18})) == 0x9bd27e30u);
  CHECK(word_of(make_inst(MOp::Mulh, 8, Operand{Reg::X19}, Operand{Reg::X20},
                          Operand{Reg::X21})) == 0x9b557e93u);
  CHECK(word_of(make_inst(MOp::Sdiv, 8, Operand{Reg::X22}, Operand{Reg::X23},
                          Operand{Reg::X24})) == 0x9ad80ef6u);
  CHECK(word_of(make_inst(MOp::Udiv, 8, Operand{Reg::X25}, Operand{Reg::X26},
                          Operand{Reg::X27})) == 0x9adb0b59u);
  CHECK(word_of(make_inst(MOp::Lsl, 8, Operand{Reg::X0}, Operand{Reg::X1},
                          Operand{Reg::X2})) == 0x9ac22020u);
  CHECK(word_of(make_inst(MOp::Lsr, 8, Operand{Reg::X3}, Operand{Reg::X4},
                          Operand{Reg::X5})) == 0x9ac52483u);
  CHECK(word_of(make_inst(MOp::Asr, 8, Operand{Reg::X6}, Operand{Reg::X7},
                          Operand{Reg::X8})) == 0x9ac828e6u);
}

TEST_CASE("immediate shifts ride ubfm and sbfm") {
  CHECK(word_of(make_inst(MOp::LslImm, 8, Operand{Reg::X9}, Operand{Reg::X10},
                          Operand{Imm{3}})) == 0xd37df149u);
  CHECK(word_of(make_inst(MOp::LsrImm, 8, Operand{Reg::X11}, Operand{Reg::X12},
                          Operand{Imm{3}})) == 0xd343fd8bu);
  CHECK(word_of(make_inst(MOp::AsrImm, 8, Operand{Reg::X13}, Operand{Reg::X14},
                          Operand{Imm{3}})) == 0x9343fdcdu);
  CHECK(word_of(make_inst(MOp::LslImm, 4, Operand{Reg::X15}, Operand{Reg::X16},
                          Operand{Imm{3}})) == 0x531d720fu);
}

TEST_CASE("wide moves and register moves") {
  CHECK(word_of(make_inst(MOp::Movz, 8, Operand{Reg::X23}, Operand{Imm{0x1234}},
                          Operand{Imm{0}})) == 0xd2824697u);
  CHECK(word_of(make_inst(MOp::Movz, 8, Operand{Reg::X24}, Operand{Imm{0x1234}},
                          Operand{Imm{16}})) == 0xd2a24698u);
  CHECK(word_of(make_inst(MOp::Movk, 8, Operand{Reg::X25}, Operand{Imm{0x5678}},
                          Operand{Imm{32}})) == 0xf2cacf19u);
  CHECK(word_of(make_inst(MOp::Movn, 8, Operand{Reg::X26}, Operand{Imm{0x1234}},
                          Operand{Imm{0}})) == 0x9282469au);
  CHECK(word_of(make_inst(MOp::MovReg, 8, Operand{Reg::X27},
                          Operand{Reg::X28})) == 0xaa1c03fbu);
}

TEST_CASE("conditional selects") {
  MInst csel = make_inst(MOp::Csel, 8, Operand{Reg::X0}, Operand{Reg::X1},
                         Operand{Reg::X2});
  csel.cond = Cond::Eq;
  CHECK(word_of(csel) == 0x9a820020u);
  MInst cset = make_inst(MOp::Cset, 8, Operand{Reg::X6});
  cset.cond = Cond::Eq;
  CHECK(word_of(cset) == 0x9a9f17e6u);
}

TEST_CASE("loads and stores pick scaled and unscaled forms by displacement") {
  CHECK(word_of(make_inst(MOp::Ldr, 8, Operand{Reg::X0}, mem_x(Reg::X1, 0))) ==
        0xf9400020u);
  CHECK(word_of(make_inst(MOp::Ldr, 8, Operand{Reg::X2}, mem_x(Reg::X3, 8))) ==
        0xf9400462u);
  CHECK(word_of(make_inst(MOp::Ldr, 8, Operand{Reg::X4}, mem_x(Reg::X5, -8))) ==
        0xf85f80a4u);
  CHECK(word_of(make_inst(MOp::Ldr, 4, Operand{Reg::X6}, mem_x(Reg::X7, 4))) ==
        0xb94004e6u);
  CHECK(word_of(make_inst(MOp::Ldrb, 1, Operand{Reg::X8}, mem_x(Reg::X9, 1))) ==
        0x39400528u);
  CHECK(word_of(make_inst(MOp::Ldrsb, 8, Operand{Reg::X10},
                          mem_x(Reg::X11, 2))) == 0x3980096au);
  CHECK(word_of(make_inst(MOp::Ldrsb, 4, Operand{Reg::X12},
                          mem_x(Reg::X13, 2))) == 0x39c009acu);
  CHECK(word_of(make_inst(MOp::Ldrh, 2, Operand{Reg::X14},
                          mem_x(Reg::X15, 2))) == 0x794005eeu);
  CHECK(word_of(make_inst(MOp::Ldrsh, 8, Operand{Reg::X16},
                          mem_x(Reg::X17, 2))) == 0x79800630u);
  CHECK(word_of(make_inst(MOp::Ldrsh, 4, Operand{Reg::X18},
                          mem_x(Reg::X19, 2))) == 0x79c00672u);
  CHECK(word_of(make_inst(MOp::Ldrsw, 4, Operand{Reg::X20},
                          mem_x(Reg::X21, 4))) == 0xb98006b4u);
  CHECK(word_of(make_inst(MOp::Str, 8, Operand{Reg::X22},
                          mem_x(Reg::X23, 16))) == 0xf9000af6u);
  CHECK(word_of(make_inst(MOp::Str, 4, Operand{Reg::X24},
                          mem_x(Reg::X25, 0))) == 0xb9000338u);
  CHECK(word_of(make_inst(MOp::Strb, 1, Operand{Reg::X26},
                          mem_x(Reg::X27, 3))) == 0x39000f7au);
  CHECK(word_of(make_inst(MOp::Strh, 2, Operand{Reg::X28},
                          mem_x(Reg::X29, 6))) == 0x79000fbcu);
  CHECK(word_of(make_inst(MOp::Ldr, 8, Operand{Reg::X8},
                          mem_x(Reg::X9, 32760))) == 0xf97ffd28u);
  CHECK(word_of(make_inst(MOp::LdrF, 4, Operand{Reg::V0}, mem_x(Reg::X1, 4))) ==
        0xbd400420u);
  CHECK(word_of(make_inst(MOp::LdrF, 8, Operand{Reg::V2}, mem_x(Reg::X3, 8))) ==
        0xfd400462u);
  CHECK(word_of(make_inst(MOp::StrF, 4, Operand{Reg::V4}, mem_x(Reg::X5, 0))) ==
        0xbd0000a4u);
  CHECK(word_of(make_inst(MOp::StrF, 8, Operand{Reg::V6}, mem_x(Reg::X7, 8))) ==
        0xfd0004e6u);
}

TEST_CASE("floating-point arithmetic") {
  CHECK(word_of(make_inst(MOp::Fadd, 4, Operand{Reg::V0}, Operand{Reg::V1},
                          Operand{Reg::V2})) == 0x1e222820u);
  CHECK(word_of(make_inst(MOp::Fadd, 8, Operand{Reg::V2}, Operand{Reg::V3},
                          Operand{Reg::V4})) == 0x1e642862u);
  CHECK(word_of(make_inst(MOp::Fsub, 8, Operand{Reg::V6}, Operand{Reg::V7},
                          Operand{Reg::V8})) == 0x1e6838e6u);
  CHECK(word_of(make_inst(MOp::Fmul, 4, Operand{Reg::V10}, Operand{Reg::V11},
                          Operand{Reg::V12})) == 0x1e2c096au);
  CHECK(word_of(make_inst(MOp::Fdiv, 8, Operand{Reg::V14}, Operand{Reg::V15},
                          Operand{Reg::V16})) == 0x1e7019eeu);
  CHECK(word_of(make_inst(MOp::Fmax, 4, Operand{Reg::V18}, Operand{Reg::V19},
                          Operand{Reg::V20})) == 0x1e344a72u);
  CHECK(word_of(make_inst(MOp::Fmin, 8, Operand{Reg::V22}, Operand{Reg::V23},
                          Operand{Reg::V24})) == 0x1e785af6u);
  CHECK(word_of(make_inst(MOp::Fneg, 4, Operand{Reg::V16},
                          Operand{Reg::V18})) == 0x1e214250u);
  CHECK(word_of(make_inst(MOp::Fabs, 4, Operand{Reg::V24},
                          Operand{Reg::V26})) == 0x1e20c358u);
}

TEST_CASE("floating-point compares") {
  CHECK(word_of(make_inst(MOp::Fcmp, 4, Operand{Reg::V26},
                          Operand{Reg::V28})) == 0x1e3c2340u);
  CHECK(word_of(make_inst(MOp::Fcmp, 8, Operand{Reg::V0})) == 0x1e602008u);
  CHECK(word_of(make_inst(MOp::Fcmp, 4, Operand{Reg::V2})) == 0x1e202048u);
}

TEST_CASE("conversions ride their mode bases") {
  CHECK(word_of(make_inst(MOp::Fcvt, 8, Operand{Reg::X2}, Operand{Reg::V4},
                          Operand{FcvtMode::F64ToI64})) == 0x9e780082u);
  CHECK(word_of(make_inst(MOp::Fcvt, 8, Operand{Reg::X0}, Operand{Reg::V2},
                          Operand{FcvtMode::F32ToI64})) == 0x9e380040u);
  CHECK(word_of(make_inst(MOp::Fcvt, 8, Operand{Reg::X4}, Operand{Reg::V6},
                          Operand{FcvtMode::F64ToIU64})) == 0x9e7900c4u);
  CHECK(word_of(make_inst(MOp::Fcvt, 8, Operand{Reg::X6}, Operand{Reg::V8},
                          Operand{FcvtMode::F32ToIU64})) == 0x9e390106u);
  CHECK(word_of(make_inst(MOp::Fcvt, 8, Operand{Reg::X10}, Operand{Reg::V12},
                          Operand{FcvtMode::F64ToI32})) == 0x1e78018au);
  CHECK(word_of(make_inst(MOp::Fcvt, 8, Operand{Reg::X0}, Operand{Reg::V2},
                          Operand{FcvtMode::F32ToI32})) == 0x1e380040u);
  CHECK(word_of(make_inst(MOp::Fcvt, 8, Operand{Reg::X4}, Operand{Reg::V6},
                          Operand{FcvtMode::F64ToIU32})) == 0x1e7900c4u);
  CHECK(word_of(make_inst(MOp::Fcvt, 8, Operand{Reg::X14}, Operand{Reg::V16},
                          Operand{FcvtMode::F32ToIU32})) == 0x1e39020eu);
  CHECK(word_of(make_inst(MOp::Fcvt, 8, Operand{Reg::V18}, Operand{Reg::X20},
                          Operand{FcvtMode::I64ToF64})) == 0x9e620292u);
  CHECK(word_of(make_inst(MOp::Fcvt, 8, Operand{Reg::V22}, Operand{Reg::X24},
                          Operand{FcvtMode::U64ToF64})) == 0x9e630316u);
  CHECK(word_of(make_inst(MOp::Fcvt, 8, Operand{Reg::V26}, Operand{Reg::X28},
                          Operand{FcvtMode::I32ToF64})) == 0x1e62039au);
  CHECK(word_of(make_inst(MOp::Fcvt, 8, Operand{Reg::V8}, Operand{Reg::X10},
                          Operand{FcvtMode::U32ToF64})) == 0x1e630148u);
  CHECK(word_of(make_inst(MOp::Fcvt, 8, Operand{Reg::V12}, Operand{Reg::X14},
                          Operand{FcvtMode::I64ToF32})) == 0x9e2201ccu);
  CHECK(word_of(make_inst(MOp::Fcvt, 8, Operand{Reg::V0}, Operand{Reg::X2},
                          Operand{FcvtMode::U64ToF32})) == 0x9e230040u);
  CHECK(word_of(make_inst(MOp::Fcvt, 8, Operand{Reg::V4}, Operand{Reg::X6},
                          Operand{FcvtMode::I32ToF32})) == 0x1e2200c4u);
  CHECK(word_of(make_inst(MOp::Fcvt, 8, Operand{Reg::V8}, Operand{Reg::X10},
                          Operand{FcvtMode::U32ToF32})) == 0x1e230148u);
  CHECK(word_of(make_inst(MOp::Fcvt, 8, Operand{Reg::V12}, Operand{Reg::V14},
                          Operand{FcvtMode::F64ToF32})) == 0x1e6241ccu);
  CHECK(word_of(make_inst(MOp::Fcvt, 8, Operand{Reg::V16}, Operand{Reg::V18},
                          Operand{FcvtMode::F32ToF64})) == 0x1e22c250u);
}

TEST_CASE("floating-point moves between files and immediates") {
  CHECK(word_of(make_inst(MOp::FmovReg, 4, Operand{Reg::V20},
                          Operand{Reg::V22})) == 0x1e2042d4u);
  CHECK(word_of(make_inst(MOp::FmovReg, 8, Operand{Reg::V24},
                          Operand{Reg::V26})) == 0x1e604358u);
  CHECK(word_of(make_inst(MOp::FmovReg, 8, Operand{Reg::X28},
                          Operand{Reg::V0})) == 0x9e66001cu);
  CHECK(word_of(make_inst(MOp::FmovReg, 8, Operand{Reg::V2},
                          Operand{Reg::X4})) == 0x9e670082u);
  CHECK(word_of(make_inst(MOp::FmovReg, 4, Operand{Reg::X6},
                          Operand{Reg::V8})) == 0x1e260106u);
  CHECK(word_of(make_inst(MOp::FmovReg, 4, Operand{Reg::V10},
                          Operand{Reg::X12})) == 0x1e27018au);
  CHECK(word_of(make_inst(MOp::FmovReg, 8, Operand{Reg::V14},
                          Operand{Reg::X16})) == 0x9e67020eu);
  CHECK(word_of(make_inst(MOp::FmovImm, 4, Operand{Reg::V0},
                          Operand{Imm{0x70}})) == 0x1e2e1000u);
  CHECK(word_of(make_inst(MOp::FmovImm, 8, Operand{Reg::V10},
                          Operand{Imm{0x70}})) == 0x1e6e100au);
}

TEST_CASE("fmov immediates are the normalized short forms only") {
  u8 imm8 = 0;
  CHECK(fmov_imm8_f64(1.0, imm8));
  CHECK(imm8 == 0x70);
  CHECK(fmov_imm8_f32(1.5f, imm8));
  CHECK(imm8 == 0x78);
  CHECK(fmov_imm8_f64(0.5, imm8));
  CHECK(imm8 == 0x60);
  CHECK(fmov_imm8_f64(16.0, imm8));
  CHECK(imm8 == 0x30);
  CHECK(fmov_imm8_f64(-1.0, imm8));
  CHECK(imm8 == 0xf0);
  CHECK(fmov_imm8_f32(3.0f, imm8));
  CHECK(imm8 == 0x08);
  CHECK(!fmov_imm8_f64(256.0, imm8));
  CHECK(!fmov_imm8_f64(0.0078125, imm8));
  CHECK(!fmov_imm8_f64(0.0, imm8));
  CHECK(!fmov_imm8_f32(0.1f, imm8));
}

TEST_CASE("materialize breaks wide constants into mov wide chunks") {
  std::vector<MInst> insts;
  emit_materialize(insts, Reg::X0, 0x12345678);
  CHECK(insts.size() == 2);
  if (insts.size() != 2) {
    return;
  }
  CHECK(insts[0].op == MOp::Movz);
  CHECK(std::get<Imm>(insts[0].at(1)).value == 0x5678);
  CHECK(std::get<Imm>(insts[0].at(2)).value == 0);
  CHECK(insts[1].op == MOp::Movk);
  CHECK(std::get<Imm>(insts[1].at(1)).value == 0x1234);
  CHECK(std::get<Imm>(insts[1].at(2)).value == 16);

  insts.clear();
  emit_materialize(insts, Reg::X3, -1);
  CHECK(insts.size() == 1);
  if (insts.size() != 1) {
    return;
  }
  CHECK(insts[0].op == MOp::Movn);

  insts.clear();
  emit_materialize(insts, Reg::X3, INT64_MIN);
  CHECK(insts.size() == 4);
  if (insts.size() != 2) {
    return;
  }
  CHECK(insts[0].op == MOp::Movn);
  CHECK(std::get<Imm>(insts[0].at(1)).value == 0xffff);
  CHECK(std::get<Imm>(insts[0].at(2)).value == 0);
  CHECK(insts[1].op == MOp::Movk);
  CHECK(std::get<Imm>(insts[1].at(1)).value == 0);
  CHECK(std::get<Imm>(insts[1].at(2)).value == 16);
  CHECK(insts[2].op == MOp::Movk);
  CHECK(std::get<Imm>(insts[2].at(1)).value == 0);
  CHECK(std::get<Imm>(insts[2].at(2)).value == 32);
  CHECK(insts[3].op == MOp::Movk);
  CHECK(std::get<Imm>(insts[3].at(1)).value == 0x8000);
  CHECK(std::get<Imm>(insts[3].at(2)).value == 48);
}

TEST_CASE("label branches patch against their offsets") {
  Body body;
  body.insts.push_back(make_inst(MOp::B, 8, Operand{Label{1}}));
  body.insts.push_back(make_inst(MOp::Nop, 8));
  MInst at_label = make_inst(MOp::Nop, 8);
  at_label.label = 1;
  body.insts.push_back(at_label);
  const Encoded encoded = encode(body);
  CHECK(encoded.bytes.size() == 12);
  if (encoded.bytes.size() != 12) {
    return;
  }
  const u32 word = static_cast<u32>(encoded.bytes[0]) |
                   static_cast<u32>(encoded.bytes[1]) << 8 |
                   static_cast<u32>(encoded.bytes[2]) << 16 |
                   static_cast<u32>(encoded.bytes[3]) << 24;
  CHECK(word == 0x14000002u);
}

TEST_CASE("symbol patches carry their relocation type") {
  Body body;
  body.symbols.push_back("foreign");
  body.insts.push_back(make_inst(MOp::Bl, 8, Operand{SymbolRef{0}}));
  body.insts.push_back(
      make_inst(MOp::Adrp, 8, Operand{Reg::X0}, Operand{SymbolRef{0}}));
  body.insts.push_back(make_inst(MOp::Addi, 8, Operand{Reg::X0},
                                 Operand{Reg::X0}, Operand{SymbolRef{0}}));
  body.insts.push_back(make_inst(MOp::B, 8, Operand{SymbolRef{0}}));
  const Encoded encoded = encode(body);
  CHECK(encoded.patches.size() == 4);
  if (encoded.patches.size() != 4) {
    return;
  }
  CHECK(encoded.patches[0].type == R_AARCH64_CALL26);
  CHECK(encoded.patches[1].type == R_AARCH64_ADR_PREL_PG_HI21);
  CHECK(encoded.patches[2].type == R_AARCH64_ADD_ABS_LO12_NC);
  CHECK(encoded.patches[3].type == R_AARCH64_JUMP26);
  for (const Encoded::Patch& patch : encoded.patches) {
    CHECK(patch.symbol == "foreign");
  }
}

TEST_CASE("aarch64 unscaled byte accesses use the 9-bit signed offset form") {
  // LDRB/STRB (immediate, unscaled): 0x38400000/0x38000000 | imm9<<12 | rn<<5 |
  // rt
  CHECK(word_of(make_inst(MOp::Ldrb, 1, Operand{Reg::X0},
                          Operand{make_mem(RegRef{Reg::X1}, -256)})) ==
        0x38500020u);  // imm9 = -256 => 0x100, rn=x1 rt=x0
  CHECK(word_of(make_inst(MOp::Strb, 1, Operand{Reg::X2},
                          Operand{make_mem(RegRef{Reg::X3}, -1)})) ==
        0x381ff062u);  // imm9 = -1   => 0x1ff, rn=x3 rt=x2
}

}  // namespace

}  // namespace codegen::direct::aarch64
