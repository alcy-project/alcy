// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <span>

#include "fpag/base/numeric.h"

namespace ir::binary {

// What `--emit=ir-bc` writes, as src/docs/ir-format.md defines it.
// One place for both writers of the form: the reader lives in
// deserialize.h and names the same constants.
inline constexpr u8 MAGIC[4] = {'A', 'L', 'I', 'R'};
// Major 6 sets bit 6 of the instruction flags (subsumes_parts); a
// reader that predates it must refuse the file rather than guess at a
// flag it never read.
// Major 8 added the layout setting records; major 9 widened the struct
// and enum rows and added the per-field layout hint table.
// Major 7 adds the pointer-width type spellings to the pre-interned
// prefix of the type table; a reader that predates it must refuse.
// Major 10 adds the convention byte to the function-type records and
// the FunctionPointer opcode; a reader that predates it must refuse
// the file rather than misread a record or an opcode it does not know.
inline constexpr u16 MAJOR = 10;
// Minor 1 adds the specialization and synthetic function lists.
// Minor 2 adds the per-type trait tables.
// Minor 3 adds associated const rows to the summary.
// Minor 4 adds the inline asm sections. A reader that predates it
// skips the sections and then rejects the InlineAsm opcode instead of
// guessing at the descriptor.
// Minor 5 adds the debug sections (function declarations, named
// locals, struct field names). A reader that predates it skips them
// and emits no debug information for the package.
// Minor 6 adds the lexical-scope section and a scope column to the
// debug-variable rows. A reader that predates it skips the section,
// and a DebugVars row it read has the scope it cannot see.
inline constexpr u16 MINOR = 6;
// Bit 0: the payload is little-endian. Always set; a reader rejects a
// file that clears it.
inline constexpr u32 FLAG_LITTLE_ENDIAN = 1;
// Sections start on this boundary.
inline constexpr usize SECTION_ALIGN = 8;
// One parametric-callee row: a kind byte, three reserved
// bytes, the function or the spec and method, and the argument range.
// The section's record count divides by it, so the writer's row and the
// reader's stride must move together.
inline constexpr usize PARAMETRIC_CALLEE_RECORD_SIZE = 24;

// The trailing footer: the XXH3-128 digest of every byte before it.
// The writer and the reader share this, so a cache that handed back
// different bytes than were written is refused rather than read.

// Section kinds, ascending in the order a writer emits them. A kind is
// never reused for a different meaning.
enum class Section : u8 {
  Strings = 1,
  Types = 2,
  Structs = 3,
  Arrays = 4,
  Slices = 5,
  Enums = 6,
  EnumVariants = 7,
  Refs = 8,
  Tuples = 9,
  Funcs = 10,
  Functions = 11,
  Blocks = 12,
  BlockParams = 13,
  Registers = 14,
  Instructions = 15,
  Operands = 16,
  Immutables = 17,
  Externals = 18,
  Files = 19,
  Spans = 20,
  AddrNames = 21,
  // The package's prelude count, a single u32. Absent means zero.
  Prelude = 22,
  // Compile-time value arguments; one u64 per row. Absent means none.
  Consts = 23,
  // The build identity `identity_digest` computes over the write input;
  // 16 bytes. A file written before this kind existed has none.
  Identity = 24,
  // The package's public surface, so a dependent can resolve against it
  // without the source. Rows: a u32 count, then per row a
  // function index (invalid for a declaration with no code), a string
  // index for the source name, the symbol kind, one flags byte, and two
  // reserved bytes. Absent means the package carries no summary.
  Summary = 25,
  // The callees a parametric body cannot name.
  // Rows: a u32 count, then per row a kind byte, three reserved bytes,
  // the function (Generic) or the spec (Dispatch), the method's string
  // index (Dispatch), and the argument range. Absent means none.
  ParametricCallees = 26,
  // The functions emitted once in their parametric form.
  // Rows: a u32 count, then that many function indexes. Absent means
  // none.
  ParametricFunctions = 27,
  // The specializations of staged items. Rows: a u32 count,
  // then that many function indexes. Absent means none.
  PreludeSpecializations = 28,
  // The bodies the specialization pass synthesized. Rows: a
  // u32 count, then that many function indexes. Absent means none.
  SyntheticFunctions = 29,
  // The per-type tables the drop and borrow passes read, aligned with
  // the type table: whether ending a value of the type runs code, and
  // whether one is never moved. Rows: a u32
  // needs_drop length and that many bytes, then a u32 not_movable
  // length and that many bytes. A dependent's merge copies the entries
  // its carried types reached into its own tables. Absent means the
  // writer measured neither.
  TypeTraits = 30,
  // Per-field layout settings, kept in a flat table that struct rows
  // address by an index and a count. Rows: a u32 count, then three
  // bytes per hint.
  LayoutHints = 31,
  // The operand rows an InlineAsm names. Rows: a u32 count, then per
  // row a kind byte, three pad bytes, and the register's string index.
  // Read before the sites that name them.
  InlineAsmOperands = 32,
  // The clobber names an InlineAsm names. Rows: a u32 count, then one
  // string index per row ("memory" for the memory fence). Read before
  // the sites that name them.
  InlineAsmClobbers = 33,
  // One inline asm site: the template and where each operand list
  // lives. Rows: a u32 count, then per row the template's string index,
  // the operand range, and the clobber range. Absent means none.
  InlineAsms = 34,
  // Where each function was declared, parallel to the function
  // table: rows of file, offset, and length like the Spans rows.
  // Absent means no function carries a declaration span.
  FuncSpans = 35,
  // One named local a debugger can show: register, type, name
  // string index, declaration span, and a flags byte (bit 0: a
  // parameter). Rows are 28 bytes. Absent means none were recorded.
  DebugVars = 36,
  // Each struct type's field names in declaration order: a u32
  // struct count, then per struct a u32 name count and that many
  // string indexes. Absent means no struct carries names.
  StructFieldNames = 37,
  // One lexical scope a debugger can name: the function it lowered
  // in, its parent scope (`U32_MAX` for the function scope), and the
  // block's source place as a span plus the 1-based line and column
  // its DIE hangs at. Absent means no scope was recorded.
  DebugScopes = 38,
};

}  // namespace ir::binary
