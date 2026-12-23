// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "codegen/direct/aarch64/entry.h"
#include "codegen/direct/aarch64/isa.h"
#include "codegen/direct/aarch64/minst.h"
#include "codegen/rodata.h"
#include "doctest/doctest.h"
#include "fpag/base/numeric.h"
#include "fpag/str/string_pool_id.h"
#include "ir/common.h"
#include "ir/function.h"
#include "ir/storage.h"
#include "ir/storage_builder.h"
#include "ir/type.h"

namespace codegen::direct::aarch64 {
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

const MInst* find_imm_mov(const std::vector<MInst>& insts,
                          const Reg dst,
                          const i64 imm) {
  for (const MInst& inst : insts) {
    if (inst.op != MOp::Movz || inst.count != 3) {
      continue;
    }
    const Reg* got_dst = std::get_if<Reg>(&inst.at(0));
    const Imm* value = std::get_if<Imm>(&inst.at(1));
    const Imm* shift = std::get_if<Imm>(&inst.at(2));
    if (got_dst != nullptr && *got_dst == dst && value != nullptr &&
        value->value == imm && shift != nullptr && shift->value == 0) {
      return &inst;
    }
  }
  return nullptr;
}

bool has_sp_register_add_sub(const std::vector<MInst>& insts) {
  for (const MInst& inst : insts) {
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

}  // namespace

TEST_CASE("aarch64 entry: freestanding main loads argc/argv and exits") {
  auto built = build_main(ir::primitive_idx(ir::TypeTag::I32));
  const ir::Function& fn = built.storage.functions()[built.fn];
  RoData rodata;
  const EntryBody entry =
      build_entry(fn, built.storage, ir::PointerWidth::W64, rodata, true);

  CHECK_FALSE(entry.returns_enum);
  // Reads argc from [sp] and pins argv at sp+8.
  CHECK(entry.insts.size() > 4);
  CHECK(entry.insts[0].op == MOp::Ldr);
  CHECK(std::get<Reg>(entry.insts[0].at(0)) == Reg::X21);
  CHECK(entry.insts[1].op == MOp::Addi);
  CHECK(std::get<Reg>(entry.insts[1].at(0)) == Reg::X22);
  // Terminates frame chain.
  CHECK(entry.insts[2].op == MOp::MovReg);
  CHECK(std::get<Reg>(entry.insts[2].at(0)) == FP);

  // Call placeholder present.
  CHECK(entry.insts[entry.call_at].op == MOp::Bl);
  // Freestanding ends with exit syscall 93.
  const MInst& svc = entry.insts.back();
  CHECK(svc.op == MOp::Svc);
  CHECK(find_imm_mov(entry.insts, Reg::X8, 93) != nullptr);
}

TEST_CASE("aarch64 entry: hosted main preserves C args and returns") {
  auto built = build_main(ir::primitive_idx(ir::TypeTag::I32));
  const ir::Function& fn = built.storage.functions()[built.fn];
  RoData rodata;
  const EntryBody entry =
      build_entry(fn, built.storage, ir::PointerWidth::W64, rodata, false);

  CHECK_FALSE(entry.returns_enum);
  // Saves x21/x22 and x30 (the runtime's return address), copies
  // argc/argv from x0/x1.
  CHECK(entry.insts[0].op == MOp::Subi);
  CHECK(entry.insts[1].op == MOp::Str);
  CHECK(entry.insts[2].op == MOp::Str);
  CHECK(entry.insts[3].op == MOp::Str);
  CHECK(std::get<Reg>(entry.insts[3].ops[0]) == Reg::X30);
  // Returns to C runtime, no exit syscall.
  CHECK(entry.insts.back().op == MOp::Ret);
  CHECK(find_imm_mov(entry.insts, Reg::X8, 93) == nullptr);
  // Restores x21/x22/x30 before ret.
  bool restored = false;
  for (usize i = 0; i + 4 < entry.insts.size(); ++i) {
    if (entry.insts[i].op == MOp::Ldr && entry.insts[i + 1].op == MOp::Ldr &&
        entry.insts[i + 2].op == MOp::Ldr &&
        entry.insts[i + 3].op == MOp::Addi &&
        entry.insts[i + 4].op == MOp::Ret) {
      restored = true;
    }
  }
  CHECK(restored);
  // The saved x30 is what the ret returns to: the wrapper's own call
  // site must not leak out as the return target.
  bool restore_lr = false;
  for (const MInst& inst : entry.insts) {
    if (inst.op == MOp::Ldr && std::get<Reg>(inst.ops[0]) == Reg::X30) {
      restore_lr = true;
    }
  }
  CHECK(restore_lr);
}

TEST_CASE(
    "aarch64 entry: Result-returning main reports Err and sets write syscall") {
  auto built = build_enum_main();
  const ir::Function& fn = built.storage.functions()[built.fn];
  RoData rodata;
  const EntryBody entry =
      build_entry(fn, built.storage, ir::PointerWidth::W64, rodata, true);

  CHECK(entry.returns_enum);
  CHECK(entry.sret_bytes > 0);
  CHECK(entry.message_at.has_value());

  // sret is allocated/released with immediate SP adjustments (never a
  // register-form add/sub with SP as a register operand).
  CHECK_FALSE(has_sp_register_add_sub(entry.insts));

  // Err path: x8 must be set to 64 (write) before the svc that prints.
  const MInst* write_sys = find_imm_mov(entry.insts, Reg::X8, 64);
  CHECK(write_sys != nullptr);
  if (write_sys != nullptr) {
    bool svc_after = false;
    bool seen = false;
    for (const MInst& inst : entry.insts) {
      if (&inst == write_sys) {
        seen = true;
        continue;
      }
      if (seen && inst.op == MOp::Svc) {
        svc_after = true;
        break;
      }
    }
    CHECK(svc_after);
  }
  // Process exit still uses syscall 93.
  CHECK(find_imm_mov(entry.insts, Reg::X8, 93) != nullptr);
  CHECK(entry.insts.back().op == MOp::Svc);
}

}  // namespace codegen::direct::aarch64
