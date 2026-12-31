// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "codegen/object/elf64.h"
#include "fpag/base/numeric.h"

namespace codegen::object {

// One type record: the graph the `full` level encodes, indexed by
// the IR type it came from. References between records are indexes
// into the same vector.
struct DebugType {
  enum class Kind : u8 {
    Unspecified,
    Basic,
    Pointer,
    Struct,
    Enumeration,
    Array,
    Subroutine,
  };
  Kind kind = Kind::Unspecified;
  std::string name;
  u64 size_bits = 0;
  u32 align_bits = 0;
  // The DWARF encoding class for a basic type (DW_ATE_*).
  u8 encoding = 0;
  // The pointee, element, or underlying type record.
  u32 base = 0;
  struct Member {
    std::string name;
    u32 type = 0;
    u64 offset_bits = 0;
  };
  std::vector<Member> members;
  struct Enumerator {
    std::string name;
    i64 value = 0;
  };
  std::vector<Enumerator> enumerators;
  // An array's element count.
  u64 count = 0;
  // A subroutine's parameter types, return type first.
  std::vector<u32> params;
};

// One named local at `full`: where it lives is its frame slot, named
// by the offset from the frame base the subprogram declares.
struct DebugVariableInfo {
  u32 function = 0;
  std::string name;
  u32 type = 0;
  u32 decl_file = 0;
  u32 decl_line = 0;
  i64 fbreg_offset = 0;
  bool is_param = false;
  // The lexical scope the binding lives in, an index into the
  // function's `blocks`; ~0u names the subprogram scope itself.
  u32 scope = ~0u;
};

// One instruction's source place within a function's line rows.
struct DebugLineRow {
  u64 offset = 0;
  u32 file = 0;
  u32 line = 0;
  u32 column = 0;
};

// One lexical scope inside a function: where its DIE hangs, and the
// byte range its instructions cover, in function-relative offsets.
struct DebugBlockInfo {
  u32 parent = ~0u;
  u32 decl_file = 0;
  u32 decl_line = 0;
  u64 offset = 0;
  u64 size = 0;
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
  // Index into DebugInfo::types for the subroutine type, or
  // ~0u when the emission carries no types.
  u32 signature_type = ~0u;
  std::vector<DebugLineRow> rows;
  // The function's lexical scopes, in package order; a block's
  // `parent` indexes this vector. A variable's `scope` indexes it
  // through the map beside the build.
  std::vector<DebugBlockInfo> blocks;
  std::unordered_map<u32, u32> scope_map;
};

// Everything one compile unit's debug sections are built from: the
// source files by index, and the functions in text order.
struct DebugInfo {
  std::vector<std::string> files;
  std::vector<DebugFunction> functions;
  // The machine's 64-bit absolute relocation type, for the address
  // fields the sections carry.
  u32 abs_reloc_type = 0;
  // The type records, indexed like the IR types they came from.
  // Empty at the `line` level.
  std::vector<DebugType> types;
  std::vector<DebugVariableInfo> variables;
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

// One function's unwind record: where its frame stands once the
// prologue has run, and where its returns sit, all as offsets from
// the function's first byte.
struct EhFunction {
  std::string symbol;
  u64 offset = 0;
  u64 size = 0;
  u64 prologue_end = 0;
  std::vector<u64> ret_offsets;
};

// The register spellings one architecture's frame rules use.
struct EhFrameShape {
  u32 stack_pointer = 0;
  u32 frame_pointer = 0;
  u32 return_register = 0;
  // The return address rides the stack at entry (x86_64's model);
  // elsewhere the prologue saves it and the frame rules say so.
  bool return_on_stack_at_entry = false;
};

// Builds the `.eh_frame` section: one common information entry
// from the shape, and a frame description per function whose
// initial location reaches the function through a relocation
// against its symbol.
[[nodiscard]] std::pair<Section, std::vector<Relocation>> build_eh_frame(
    const std::vector<EhFunction>& functions,
    const EhFrameShape& shape,
    u32 abs_reloc_type,
    u32 section_index);

}  // namespace codegen::object
