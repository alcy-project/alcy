// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <string>
#include <vector>

#include "codegen/object/elf64.h"
#include "fpag/base/numeric.h"

namespace codegen::object {

// One instruction's source place within a function's line rows.
struct DebugLineRow {
  u64 offset = 0;
  u32 file = 0;
  u32 line = 0;
  u32 column = 0;
};

// One function's debug record: where its bytes sit in `.text`, and
// the places its instructions came from, by rising offset.
struct DebugFunction {
  std::string symbol;
  std::string name;
  u64 offset = 0;
  u64 size = 0;
  u32 decl_file = 0;
  u32 decl_line = 0;
  bool external = false;
  std::vector<DebugLineRow> rows;
};

// Everything one compile unit's debug sections are built from: the
// source files by index, and the functions in text order.
struct DebugInfo {
  std::vector<std::string> files;
  std::vector<DebugFunction> functions;
  // The machine's 64-bit absolute relocation type, for the address
  // fields the sections carry.
  u32 abs_reloc_type = 0;
};

// The three debug sections and the relocations between them, built
// for the section indexes the caller places them at (`line`, then
// `abbrev`, then `info`, after the code at `text_section`).
struct DebugSections {
  Section line;
  Section abbrev;
  Section info;
  std::vector<Relocation> relocations;
};

// Builds DWARF 5 line tables and a compile unit with one subprogram
// per function. Strings ride inline, so no string section is
// needed; addresses reach the code through relocations against the
// function symbols.
[[nodiscard]] DebugSections build_debug_sections(const DebugInfo& info,
                                                 u32 text_section,
                                                 u32 line_section,
                                                 u32 info_section);

}  // namespace codegen::object
