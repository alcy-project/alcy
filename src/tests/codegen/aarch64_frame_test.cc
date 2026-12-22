// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <iterator>

#include "codegen/direct/aarch64/frame.h"
#include "codegen/direct/aarch64/isa.h"
#include "codegen/direct/aarch64/minst.h"
#include "doctest/doctest.h"

namespace codegen::direct::aarch64 {
namespace {

u32 saved_index(const Reg reg) {
  for (u32 i = 0; i < std::size(SAVED_REGS); ++i) {
    if (SAVED_REGS[i] == reg) {
      return i;
    }
  }
  return static_cast<u32>(-1);
}

}  // namespace

TEST_CASE(
    "The aarch64 frame keeps the walk roots and touched callee-saved regs") {
  Body body;
  const Frame plain = layout_frame(body);
  CHECK(plain.save_reg[saved_index(FP)]);
  CHECK(plain.save_reg[saved_index(LR)]);
  CHECK(plain.save_reg[saved_index(SRET_HOLD)]);
  CHECK_FALSE(plain.save_reg[saved_index(Reg::X19)]);
  CHECK_FALSE(plain.save_reg[saved_index(Reg::X20)]);

  // A call writes the return address through the link register, so a
  // body that reaches one keeps LR saved (it is already unconditional,
  // but the scan must not clear it).
  body.insts.push_back(make_inst(MOp::Bl, 8, Operand{Label{0}}));
  const Frame calling = layout_frame(body);
  CHECK(calling.save_reg[saved_index(LR)]);

  body.insts.push_back(make_inst(MOp::Add, 8, Operand{Reg::X20},
                                 Operand{Reg::X9}, Operand{Reg::X10}));
  const Frame using_x20 = layout_frame(body);
  CHECK(using_x20.save_reg[saved_index(Reg::X20)]);
  CHECK_FALSE(using_x20.save_reg[saved_index(Reg::X19)]);
}

TEST_CASE("The aarch64 frame lays out vregs above the outgoing area") {
  Body body;
  body.outgoing = 16;
  body.vreg_sizes = {1, 4, 8, 16};
  body.vreg_signed = {true, false, false, false};
  body.vreg_float = {false, true, false, false};
  const Frame frame = layout_frame(body);

  CHECK(frame.outgoing == 16);
  CHECK(frame.vreg_disp.size() == 4);
  CHECK(frame.vreg_disp[0] == 16);
  CHECK(frame.vreg_disp[1] == 24);
  CHECK(frame.vreg_disp[2] == 32);
  CHECK(frame.vreg_disp[3] == 40);
  // 16 (outgoing) + 8+8+8+16 (vregs, min slot 8) + 12*8 (save area)
  // = 152, aligned to 16 = 160.
  CHECK(frame.size == 160);
  CHECK(frame.vreg_signed == body.vreg_signed);
  CHECK(frame.vreg_float == body.vreg_float);
}

}  // namespace codegen::direct::aarch64
