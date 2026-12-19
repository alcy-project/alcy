// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <algorithm>
#include <array>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "base/hash.h"
#include "doctest/doctest.h"
#include "fpag/base/numeric.h"
#include "ir/binary_format.h"
#include "ir/storage.h"
#include "ir/symbol_table.h"
#include "ir/type.h"
#include "ir/write_input.h"
#include "tests/ir/ir_fixtures.h"

namespace ir {

TEST_CASE("The binary form frames its sections and hashes its bytes") {
  ir::SymbolTable strings;
  const Storage storage = test::composite_storage(strings);
  const std::vector<u8> bytes = test::composite_bytes(strings, storage);
  const std::span<const u8> file(bytes);

  CHECK(bytes.size() > 64);
  CHECK(std::string_view(reinterpret_cast<const char*>(bytes.data()), 4) ==
        "ALIR");
  const usize version_len = test::read_u32(file, 16);
  CHECK(test::read_u16(file, 4) == binary::MAJOR);
  CHECK(test::read_u16(file, 6) == binary::MINOR);
  CHECK(test::read_u32(file, 8) == binary::FLAG_LITTLE_ENDIAN);
  CHECK(test::read_u32(file, 12) == 64);
  CHECK(std::string_view(reinterpret_cast<const char*>(bytes.data() + 20),
                         version_len) == "0.0.0-test");

  const usize table_at = 20 + version_len + 8;
  const usize count = test::read_u64(file, 20 + version_len);
  // The composite fixture writes the tables a package always carries,
  // then the identity and the trait tables the fixture fills.
  const u32 KINDS[] = {
      static_cast<u32>(binary::Section::Strings),
      static_cast<u32>(binary::Section::Types),
      static_cast<u32>(binary::Section::Structs),
      static_cast<u32>(binary::Section::Arrays),
      static_cast<u32>(binary::Section::Slices),
      static_cast<u32>(binary::Section::Enums),
      static_cast<u32>(binary::Section::EnumVariants),
      static_cast<u32>(binary::Section::Refs),
      static_cast<u32>(binary::Section::Tuples),
      static_cast<u32>(binary::Section::Funcs),
      static_cast<u32>(binary::Section::Functions),
      static_cast<u32>(binary::Section::Blocks),
      static_cast<u32>(binary::Section::BlockParams),
      static_cast<u32>(binary::Section::Registers),
      static_cast<u32>(binary::Section::Instructions),
      static_cast<u32>(binary::Section::Operands),
      static_cast<u32>(binary::Section::Immutables),
      static_cast<u32>(binary::Section::Externals),
      static_cast<u32>(binary::Section::Files),
      static_cast<u32>(binary::Section::Spans),
      static_cast<u32>(binary::Section::AddrNames),
      static_cast<u32>(binary::Section::Identity),
      static_cast<u32>(binary::Section::TypeTraits),
  };
  CHECK(count == std::size(KINDS));
  // The kinds are the format's, in order, and nothing overlaps.
  usize previous_end = table_at + count * 24;
  for (usize i = 0; i < count; ++i) {
    const usize at = table_at + i * 24;
    const u32 kind = test::read_u32(file, at);
    CHECK(i < std::size(KINDS));
    CHECK(kind == KINDS[i < std::size(KINDS) ? i : 0]);
    CHECK(test::read_u32(file, at + 4) == 0);
    const u64 offset = test::read_u64(file, at + 8);
    const u64 size = test::read_u64(file, at + 16);
    CHECK(offset % binary::SECTION_ALIGN == 0);
    CHECK(offset >= previous_end);
    CHECK(offset + size <= bytes.size() - 16);
    previous_end = offset + size;
  }

  // The identity: 16 bytes, the digest the recipe in `identity_digest`
  // computes over the tables above.
  const std::array<std::string_view, 1> names{"main.al"};
  usize identity_at = table_at;
  for (usize i = 0; i < count; ++i) {
    if (test::read_u32(file, table_at + i * 24) ==
        static_cast<u32>(binary::Section::Identity)) {
      identity_at = table_at + i * 24;
    }
  }
  CHECK(test::read_digest128(file, test::read_u64(file, identity_at + 8)) ==
        identity_digest(FileTable{.names = names, .hashes = {}},
                        PointerWidth::W64, "0.0.0-test"));

  // The footer is the writer's digest of everything before it.
  CHECK(test::read_digest128(file, bytes.size() - 16) ==
        base::hash128(file.first(bytes.size() - 16)));
}

TEST_CASE("The binary form holds the strings the tables reference") {
  ir::SymbolTable strings;
  const Storage storage = test::composite_storage(strings);
  const std::vector<u8> bytes = test::composite_bytes(strings, storage);
  const std::span<const u8> file(bytes);

  const usize strings_at = test::section_at(file, binary::Section::Strings);
  CHECK(test::read_u32(file, strings_at) >= 6);
  const usize strings_count = test::read_u32(file, strings_at);
  std::vector<std::string> found;
  usize at = strings_at + 4;
  for (usize i = 0; i < strings_count; ++i) {
    const usize length = test::read_u32(file, at);
    at += 4;
    found.emplace_back(reinterpret_cast<const char*>(bytes.data() + at),
                       length);
    at += length;
  }
  const auto has = [&found](std::string_view want) {
    return std::find(found.begin(), found.end(), want) != found.end();
  };
  CHECK(has("main"));
  CHECK(has("alcy_print"));
  CHECK(has("Point"));
  CHECK(has("Shape"));
  CHECK(has("Circle"));
  CHECK(has("x"));
  CHECK(has("main.al"));
}

TEST_CASE("The same package serializes to the same bytes") {
  ir::SymbolTable strings;
  const Storage storage = test::composite_storage(strings);
  const std::vector<u8> first = test::composite_bytes(strings, storage);
  const std::vector<u8> second = test::composite_bytes(strings, storage);
  CHECK(first == second);
}

}  // namespace ir
