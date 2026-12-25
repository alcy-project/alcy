// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <optional>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "codegen/direct/riscv64/entry.h"
#include "codegen/direct/riscv64/isa.h"
#include "codegen/direct/riscv64/minst.h"
#include "codegen/rodata.h"
#include "doctest/doctest.h"
#include "fpag/base/numeric.h"
#include "fpag/str/string_pool_id.h"
#include "ir/common.h"
#include "ir/function.h"
#include "ir/storage.h"
#include "ir/storage_builder.h"
#include "ir/type.h"

namespace codegen::direct::riscv64 {
namespace {

struct Built {
  ir::Storage storage;
  ir::FunctionIdx fn = ir::FunctionIdx::invalid();
};

Built build_main(ir::TypeIdx return_type) {
  ir::StorageBuilder builder;
  const ir::BlockIdx block = builder.block({
      .instrs = ir::InstructionIdxRange{},
      .block_params = {},
  });
  const ir::FunctionIdx fn = builder.function({
      .meta = {.return_type = return_type,
               .param_types = {},
               .name = str::EMPTY_STRING_ID,
               .path = str::EMPTY_STRING_ID,
               .kind = ir::SymbolKind::Free,
               .generics = {}},
      .blocks = {block, 1},
  });
  ir::StorageState failed;
  auto built = std::move(builder).build(&failed);
  ir::Storage storage = built.is_ok() ? std::move(built).unwrap().unwrap()
                                      : ir::Storage(std::move(failed));
  return Built{.storage = std::move(storage), .fn = fn};
}

Built build_enum_main() {
  ir::StorageBuilder builder;
  const ir::EnumVariantTypeIdx ok =
      builder.enum_variant(str::EMPTY_STRING_ID, {});
  (void)builder.enum_variant(str::EMPTY_STRING_ID, {});
  const ir::TypeIdx result = builder.enum_type(
      str::EMPTY_STRING_ID, ir::EnumVariantTypeIdxRange{ok, 2}, {});
  const ir::BlockIdx block = builder.block({
      .instrs = ir::InstructionIdxRange{},
      .block_params = {},
  });
  const ir::FunctionIdx fn = builder.function({
      .meta = {.return_type = result,
               .param_types = {},
               .name = str::EMPTY_STRING_ID,
               .path = str::EMPTY_STRING_ID,
               .kind = ir::SymbolKind::Free,
               .generics = {}},
      .blocks = {block, 1},
  });
  ir::StorageState failed;
  auto built = std::move(builder).build(&failed);
  ir::Storage storage = built.is_ok() ? std::move(built).unwrap().unwrap()
                                      : ir::Storage(std::move(failed));
  return Built{.storage = std::move(storage), .fn = fn};
}

const MInst* find_imm_addi(const std::vector<MInst>& insts,
                           const Reg dst,
                           const Reg src,
                           const i64 imm) {
  for (const MInst& inst : insts) {
    if (inst.op != MOp::Addi || inst.count != 3) {
      continue;
    }
    const Reg* got_dst = std::get_if<Reg>(&inst.at(0));
    const Reg* got_src = std::get_if<Reg>(&inst.at(1));
    const Imm* got_imm = std::get_if<Imm>(&inst.at(2));
    if (got_dst != nullptr && *got_dst == dst && got_src != nullptr &&
        *got_src == src && got_imm != nullptr && got_imm->value == imm) {
      return &inst;
    }
  }
  return nullptr;
}

}  // namespace

TEST_CASE("riscv64 entry: freestanding main reads argc/argv and exits") {
  auto built = build_main(ir::primitive_idx(ir::TypeTag::I32));
  const ir::Function& fn = built.storage.functions()[built.fn];
  RoData rodata;
  const EntryBody entry =
      build_entry(fn, built.storage, ir::PointerWidth::W64, rodata, true);

  CHECK_FALSE(entry.returns_enum);
  // Reads argc from [sp], argv from sp+8, and terminates the frame chain.
  CHECK(entry.insts.size() > 5);
  CHECK(entry.insts[0].op == MOp::Ld);
  CHECK(std::get<Reg>(entry.insts[0].at(0)) == Reg::X21);
  CHECK(entry.insts[1].op == MOp::Addi);
  CHECK(std::get<Reg>(entry.insts[1].at(0)) == Reg::X22);
  CHECK(std::get<Reg>(entry.insts[1].at(1)) == SP);

  // Call placeholder is jal ra.
  CHECK(entry.insts[entry.call_at].op == MOp::Jal);
  CHECK(std::get<Reg>(entry.insts[entry.call_at].at(0)) == RA);

  // Exit by ecall 93.
  CHECK(find_imm_addi(entry.insts, A7, ZERO, 93) != nullptr);
  CHECK(entry.insts.back().op == MOp::Ecall);
}

TEST_CASE("riscv64 entry: hosted main receives C args and returns") {
  auto built = build_main(ir::primitive_idx(ir::TypeTag::I32));
  const ir::Function& fn = built.storage.functions()[built.fn];
  RoData rodata;
  const EntryBody entry =
      build_entry(fn, built.storage, ir::PointerWidth::W64, rodata, false);

  CHECK_FALSE(entry.returns_enum);
  CHECK(entry.insts[0].op == MOp::Addi);
  CHECK(entry.insts[1].op == MOp::Sd);
  CHECK(entry.insts[2].op == MOp::Sd);
  CHECK(entry.insts[3].op == MOp::Sd);
  // The wrapper's own jal overwrites ra, so ra is saved with the pinned
  // registers and restored before the return to the C caller.
  CHECK(std::get<Reg>(entry.insts[1].at(0)) == RA);
  CHECK(std::get<Reg>(entry.insts[2].at(0)) == Reg::X21);
  CHECK(std::get<Reg>(entry.insts[3].at(0)) == Reg::X22);
  CHECK(find_imm_addi(entry.insts, Reg::X21, A0, 0) != nullptr);
  CHECK(find_imm_addi(entry.insts, Reg::X22, A1, 0) != nullptr);

  // Hosted returns to the C caller.
  CHECK(entry.insts.back().op == MOp::Jalr);
  CHECK(std::get<Reg>(entry.insts.back().at(0)) == ZERO);
  CHECK(std::get<Reg>(entry.insts.back().at(1)) == RA);
}

TEST_CASE("riscv64 entry: Result-returning main reports Err then exits") {
  auto built = build_enum_main();
  const ir::Function& fn = built.storage.functions()[built.fn];
  RoData rodata;
  const EntryBody entry =
      build_entry(fn, built.storage, ir::PointerWidth::W64, rodata, true);

  CHECK(entry.returns_enum);
  CHECK(entry.sret_bytes > 0);
  CHECK(entry.message_at.has_value());

  // Err path prints to stderr via write (a7=64, a0=2) then exits 1.
  CHECK(find_imm_addi(entry.insts, A7, ZERO, 64) != nullptr);
  CHECK(find_imm_addi(entry.insts, A0, ZERO, 2) != nullptr);
  CHECK(find_imm_addi(entry.insts, A0, ZERO, 1) != nullptr);
  CHECK(find_imm_addi(entry.insts, A7, ZERO, 93) != nullptr);
  CHECK(entry.insts.back().op == MOp::Ecall);
}

}  // namespace codegen::direct::riscv64
