// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "codegen/direct/aarch64/isa.h"
#include "codegen/direct/aarch64/minst.h"
#include "codegen/direct/aarch64/rodata.h"
#include "codegen/direct/aarch64/runtime.h"
#include "doctest/doctest.h"

namespace codegen::direct::aarch64::runtime {
namespace {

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

bool has_svc(const std::vector<MInst>& insts) {
  for (const MInst& inst : insts) {
    if (inst.op == MOp::Svc) {
      return true;
    }
  }
  return false;
}

bool defines_symbol(const Body& body, const std::string_view name) {
  for (const std::string& symbol : body.symbols) {
    if (symbol == name) {
      return true;
    }
  }
  return false;
}

}  // namespace

TEST_CASE("aarch64 runtime: defines the direct runtime entry points") {
  CHECK(defines("alcy_alloc"));
  CHECK(defines("alcy_dealloc"));
  CHECK(defines("alcy_panic"));
  CHECK(defines("alcy_arg_count"));
  CHECK(defines("alcy_arg_ptr"));
  CHECK(defines("alcy_environ_entry"));
  CHECK(defines("alcy_sys_write"));
  CHECK(defines("alcy_sys_read"));
  CHECK(defines("memcpy"));
  CHECK_FALSE(defines("not_a_runtime_symbol"));
}

TEST_CASE("aarch64 runtime: syscall wrapper loads x8 and traps") {
  RoData rodata;
  const Body body = build("alcy_sys_write", rodata, false);
  CHECK(find_imm_mov(body.insts, Reg::X8, 64) != nullptr);
  CHECK(has_svc(body.insts));
}

TEST_CASE("aarch64 runtime: arg_count returns the pinned argc register") {
  RoData rodata;
  const Body body = build("alcy_arg_count", rodata, false);
  CHECK(body.insts.size() == 1);
  CHECK(body.insts[0].op == MOp::MovReg);
  CHECK(std::get<Reg>(body.insts[0].at(0)) == Reg::X0);
  CHECK(std::get<Reg>(body.insts[0].at(1)) == Reg::X21);
}

TEST_CASE("aarch64 runtime: panic without backtrace exits with status 1") {
  RoData rodata;
  const Body body = build("alcy_panic", rodata, false);
  CHECK(find_imm_mov(body.insts, Reg::X8, 93) != nullptr);
  CHECK(find_imm_mov(body.insts, Reg::X0, 1) != nullptr);
  CHECK(has_svc(body.insts));
  CHECK_FALSE(defines_symbol(body, "alcy_bt_funcs_array"));
}

TEST_CASE("aarch64 runtime: alloc uses mmap and exits on failure") {
  RoData rodata;
  const Body body = build("alcy_alloc", rodata, false);
  CHECK(find_imm_mov(body.insts, Reg::X8, 222) != nullptr);  // mmap
  CHECK(find_imm_mov(body.insts, Reg::X8, 93) != nullptr);   // exit on failure
  CHECK(find_imm_mov(body.insts, Reg::X8, 64) != nullptr);   // write message
  CHECK(has_svc(body.insts));
}

}  // namespace codegen::direct::aarch64::runtime
