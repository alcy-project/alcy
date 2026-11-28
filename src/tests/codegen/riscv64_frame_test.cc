// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <iterator>

#include "codegen/direct/riscv64/frame.h"
#include "codegen/direct/riscv64/isa.h"
#include "codegen/direct/riscv64/minst.h"
#include "doctest/doctest.h"

namespace codegen::direct::riscv64 {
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

TEST_CASE("The riscv64 frame keeps only the registers a body touches") {
  Body body;
  const Frame plain = layout_frame(body);
  CHECK(plain.save_reg[saved_index(S1)]);
  CHECK(plain.save_reg[saved_index(Reg::X25)]);
  CHECK_FALSE(plain.save_reg[saved_index(RA)]);
  CHECK_FALSE(plain.save_reg[saved_index(S2)]);

  body.insts.push_back(make_inst(MOp::Jal, 8, Operand{RA}, Operand{Imm{0}}));
  const Frame calling = layout_frame(body);
  CHECK(calling.save_reg[saved_index(RA)]);

  body.insts.push_back(
      make_inst(MOp::Add, 8, Operand{S2}, Operand{T0}, Operand{T1}));
  const Frame using_s2 = layout_frame(body);
  CHECK(using_s2.save_reg[saved_index(S2)]);
}

}  // namespace codegen::direct::riscv64
