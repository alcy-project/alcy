// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "codegen/object/elf64.h"
#include "fpag/base/numeric.h"

namespace codegen::direct {

// One entry in a backtrace table: its offset within the text, a byte
// count for functions, and the name the runtime prints. Sites carry
// only the offset.
struct BacktraceEntry {
  i64 offset = 0;
  u64 size = 0;
  std::string text;
};

struct BacktraceTables {
  std::vector<BacktraceEntry> functions;
  std::vector<BacktraceEntry> sites;
  bool enabled = false;

  [[nodiscard]] u64 functions_size() const;
  [[nodiscard]] u64 sites_size() const;
};

// Names one backtrace array in the object: a local object symbol over
// the bytes the table occupies. Both array names are spelled by the
// emission that writes the array's bytes.
void add_backtrace_symbol(object::Object& object,
                          std::string_view name,
                          u64 offset,
                          u64 size);

// Append both tables to the text bytes and name them in the object.
void emit_tables(const BacktraceTables& tables,
                 u64 functions_start,
                 u64 sites_start,
                 std::vector<u8>& bytes,
                 object::Object& object);

}  // namespace codegen::direct
