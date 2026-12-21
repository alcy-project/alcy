// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <string>
#include <vector>

#include "codegen/direct/aarch64/isa.h"
#include "codegen/direct/aarch64/minst.h"
#include "codegen/direct/aarch64/printer.h"
#include "codegen/object/elf64.h"
#include "doctest/doctest.h"
#include "fpag/base/numeric.h"

namespace codegen::direct::aarch64 {
namespace {

bool contains(const std::string& text, const std::string& part) {
  return text.find(part) != std::string::npos;
}

object::Object text_object(const usize size) {
  object::Object object;
  object.sections.push_back(object::Section{
      .name = ".text",
      .bytes = std::vector<u8>(size, 0),
      .align = 16,
      .exec = true,
      .alloc = true,
      .bits = true,
  });
  return object;
}

}  // namespace

TEST_CASE("The aarch64 printer writes fixed-width instructions") {
  Body body;
  body.symbols.push_back("callee");
  MInst first =
      make_inst(MOp::Addi, 8, Operand{Reg::X0}, Operand{ZERO}, Operand{Imm{7}});
  first.label = 0;
  body.insts.push_back(first);
  body.insts.push_back(make_inst(MOp::Ldr, 8, Operand{Reg::X1},
                                 Operand{Mem{.base = RegRef{SP}, .disp = 8}}));
  body.insts.push_back(make_inst(MOp::Bl, 8, Operand{SymbolRef{0}}));
  MInst branch = make_inst(MOp::Bcond, 8, Operand{Label{0}});
  branch.cond = Cond::Ne;
  body.insts.push_back(branch);
  body.insts.push_back(
      make_inst(MOp::FmovImm, 4, Operand{Reg::V2}, Operand{Imm{0x70}}));
  body.insts.push_back(make_inst(MOp::Svc, 8));

  object::Object object = text_object(body.insts.size() * 4);
  std::vector<PrintedBody> bodies{PrintedBody{
      "fn", body, object::SymbolBind::Local, 0, body.insts.size() * 4}};
  const std::string text = print_assembly(object, bodies);
  CHECK(contains(text, "fn:\n"));
  CHECK(contains(text, "\tadd x0, xzr, #7\n"));
  CHECK(contains(text, "\tldr x1, [sp, #8]\n"));
  CHECK(contains(text, "\tbl callee\n"));
  CHECK(contains(text, "\tb.ne fn..L0\n"));
  CHECK(contains(text, "\tfmov s2, #1.0\n"));
  CHECK(contains(text, "\tsvc #0\n"));
}

TEST_CASE("The aarch64 printer spells address pairs against symbols") {
  Body body;
  body.symbols.push_back("data");
  body.insts.push_back(
      make_inst(MOp::Adrp, 8, Operand{Reg::X0}, Operand{SymbolRef{0}}));
  body.insts.push_back(make_inst(MOp::Addi, 8, Operand{Reg::X0},
                                 Operand{Reg::X0}, Operand{SymbolRef{0}}));

  object::Object object = text_object(body.insts.size() * 4);
  std::vector<PrintedBody> bodies{PrintedBody{
      "fn", body, object::SymbolBind::Local, 0, body.insts.size() * 4}};
  const std::string text = print_assembly(object, bodies);
  CHECK(contains(text, "\tadrp x0, :pg_hi21:(data)\n"));
  CHECK(contains(text, "\tadd x0, x0, :lo12:(data)\n"));
}

}  // namespace codegen::direct::aarch64
