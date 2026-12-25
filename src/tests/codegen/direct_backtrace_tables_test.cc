// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <cstdint>
#include <string>
#include <vector>

#include "codegen/direct/backtrace_tables.h"
#include "codegen/object/elf64.h"
#include "doctest/doctest.h"
#include "fpag/base/numeric.h"
#include "symbol/mangle.h"

namespace codegen::direct {
namespace {

u64 read_u64(const std::vector<u8>& bytes, const u64 at) {
  u64 value = 0;
  for (u32 i = 0; i < 8; ++i) {
    value |= static_cast<u64>(bytes[at + i]) << (i * 8);
  }
  return value;
}

}  // namespace

TEST_CASE("emit_tables lays out backtrace records and names the arrays") {
  BacktraceTables tables;
  tables.enabled = true;
  tables.functions.push_back(
      BacktraceEntry{.offset = 16, .size = 32, .text = "f"});
  tables.sites.push_back(
      BacktraceEntry{.offset = 24, .size = 0, .text = "m.al:1:2"});

  std::vector<u8> bytes;
  object::Object object;
  emit_tables(tables, /*functions_start=*/8,
              /*sites_start=*/8 + tables.functions_size(), bytes, object);

  // functions_start alignment padding is zeroed.
  for (u32 at = 0; at < 8; ++at) {
    CHECK(bytes[at] == 0);
  }
  // Function record: offset, size, name_len, pad, name bytes padded to 8.
  CHECK(read_u64(bytes, 8) == 16);
  CHECK(read_u64(bytes, 16) == 32);
  CHECK(read_u64(bytes, 24) == 1);
  CHECK(read_u64(bytes, 32) == 0);
  CHECK(bytes[40] == static_cast<u8>('f'));
  // Terminator follows the 40-byte header+name record (rounded to 8 = 40).
  CHECK(read_u64(bytes, 48) == 0xffffffffffffffffull);

  const u64 sites = 8 + tables.functions_size();
  CHECK(read_u64(bytes, sites) == 24);
  CHECK(read_u64(bytes, sites + 8) == 0);
  CHECK(read_u64(bytes, sites + 16) == 8);
  CHECK(std::string(reinterpret_cast<const char*>(&bytes[sites + 32]), 8) ==
        "m.al:1:2");

  CHECK(object.symbols.size() == 2);
  if (object.symbols.size() != 2) {
    return;
  }
  CHECK(object.symbols[0].name ==
        symbol::runtime_symbol("backtrace::funcs_array"));
  CHECK(object.symbols[0].offset == 8);
  CHECK(object.symbols[0].type == object::SymbolType::Object);
  CHECK(object.symbols[1].name ==
        symbol::runtime_symbol("backtrace::sites_array"));
  CHECK(object.symbols[1].offset == sites);
}

}  // namespace codegen::direct
