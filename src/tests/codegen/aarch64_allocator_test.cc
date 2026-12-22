// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <iterator>
#include <variant>

#include "codegen/direct/aarch64/allocator.h"
#include "codegen/direct/aarch64/frame.h"
#include "codegen/direct/aarch64/isa.h"
#include "codegen/direct/aarch64/minst.h"
#include "doctest/doctest.h"

namespace codegen::direct::aarch64 {
namespace {

bool has_sp_register_add_sub(const Body& body) {
  for (const MInst& inst : body.insts) {
    if (inst.op != MOp::Add && inst.op != MOp::Sub) {
      continue;
    }
    for (u32 at = 0; at < inst.count; ++at) {
      const Reg* reg = std::get_if<Reg>(&inst.ops[at]);
      if (reg != nullptr && *reg == SP) {
        return true;
      }
    }
  }
  return false;
}

const MInst* find_op(const Body& body, const MOp op) {
  for (const MInst& inst : body.insts) {
    if (inst.op == op) {
      return &inst;
    }
  }
  return nullptr;
}

}  // namespace

TEST_CASE("aarch64 allocator keeps stack math off the register-form SP trap") {
  Body body;
  body.vreg_sizes = {8};
  body.vreg_signed = {false};
  body.vreg_float = {false};
  Frame frame = layout_frame(body);
  // Force a displacement that is neither an 8-byte scaled immediate nor a
  // 9-bit unscaled immediate so the allocator must materialize an address.
  frame.vreg_disp[0] = 5000;

  body.insts.push_back(make_inst(MOp::Ldr, 8, Operand{VReg{0}},
                                 Operand{make_mem(RegRef{VReg{0}}, 0)}));
  allocate(body, frame);

  CHECK_FALSE(has_sp_register_add_sub(body));
  // The load still happens (through a materialized address).
  CHECK(find_op(body, MOp::Ldr) != nullptr);
}

TEST_CASE("aarch64 allocator sign-extends 4-byte signed vreg loads") {
  Body body;
  body.vreg_sizes = {4};
  body.vreg_signed = {true};
  body.vreg_float = {false};
  Frame frame = layout_frame(body);
  body.insts.push_back(make_inst(MOp::Add, 8, Operand{Reg::X0},
                                 Operand{VReg{0}}, Operand{Reg::X1}));
  allocate(body, frame);

  const MInst* load = find_op(body, MOp::Ldrsw);
  CHECK(load != nullptr);
  if (load == nullptr) {
    return;
  }
  CHECK(load->width == 8);
}

TEST_CASE("aarch64 allocator lowers float vreg copies as fmov") {
  Body body;
  body.vreg_sizes = {8, 8};
  body.vreg_signed = {false, false};
  body.vreg_float = {true, true};
  Frame frame = layout_frame(body);
  body.insts.push_back(
      make_inst(MOp::MovReg, 8, Operand{VReg{1}}, Operand{VReg{0}}));
  allocate(body, frame);

  CHECK(find_op(body, MOp::FmovReg) != nullptr);
}

TEST_CASE("aarch64 allocator materializes a non-last immediate operand") {
  Body body;
  body.vreg_sizes = {8};
  body.vreg_signed = {false};
  body.vreg_float = {false};
  Frame frame = layout_frame(body);
  // Immediate in operand 1 of an immediate-form ALU op: must not remain an
  // immediate there (that slot is a register field in the encoding).
  body.insts.push_back(make_inst(MOp::Eori, 8, Operand{VReg{0}},
                                 Operand{Imm{1}}, Operand{Reg::X1}));
  allocate(body, frame);

  bool saw_eor_like = false;
  for (const MInst& inst : body.insts) {
    if (inst.op == MOp::Eor || inst.op == MOp::Eori) {
      saw_eor_like = true;
      CHECK_FALSE(std::holds_alternative<Imm>(inst.at(1)));
    }
  }
  CHECK(saw_eor_like);
}

}  // namespace codegen::direct::aarch64
