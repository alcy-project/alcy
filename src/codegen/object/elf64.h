// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <string>
#include <vector>

#include "fpag/base/numeric.h"

namespace codegen::object {

// One section's bytes as the emitter laid them out. The writer places the
// sections in the order given and appends the symbol, string, and section
// name tables a relocatable object needs; a caller never spells those.
struct Section {
  std::string name;
  std::vector<u8> bytes;
  // Alignment the section start is rounded up to, in bytes.
  u64 align = 1;
  bool exec = false;
  bool write = false;
  bool alloc = false;
  // False for a section the linker reserves without copying, which is
  // how `.bss` is spelled; every section an emitter fills is true.
  bool bits = true;
};

struct Relocation {
  // The section that carries the patched bytes, and the offset inside it.
  u32 section = 0;
  u64 offset = 0;
  // The machine's own relocation type number for this patch (R_X86_64_*,
  // R_RISCV_*, R_AARCH64_*): the writer records it verbatim, and each
  // backend spells the numbers its patches need.
  u32 type = 0;
  // The symbol the patch reaches, spelled as the object's own `Symbol`.
  std::string symbol;
  i64 addend = 0;
};

enum class SymbolBind : u8 { Local, Global };
enum class SymbolType : u8 { Notype, Object, Func };

struct Symbol {
  std::string name;
  // The section the symbol names, and the offset inside it. A symbol
  // whose section is `UNDEFINED` names something another object
  // carries, which is how a runtime body reaches the platform's own
  // allocator; the relocation that reaches it resolves at the link.
  static constexpr u32 UNDEFINED = 0xffffffff;
  u32 section = 0;
  u64 offset = 0;
  u64 size = 0;
  SymbolBind bind = SymbolBind::Global;
  SymbolType type = SymbolType::Notype;
};

// One relocatable object's contents, ready to write.
struct Object {
  std::vector<Section> sections;
  std::vector<Symbol> symbols;
  std::vector<Relocation> relocations;
};

// The ELF machine an object names. The section and symbol layout is
// shared; the machine selects the header's e_machine. The enumerators
// spell the spec's own names
// (EM_X86_64, EM_RISCV, EM_AARCH64), so the proper nouns keep them.
// NOLINTNEXTLINE(readability-identifier-naming)
enum class Machine : u8 { X86_64 = 62, Aarch64 = 183, Riscv64 = 243 };

// Writes a relocatable ELF64 for `machine`. The symbol order is the
// table's own: section symbols for the sections relocations touch, then
// the locals, then the globals, and a relocation resolves the name it
// carries against that table. A name no symbol carries is an emitter
// bug, not an input the reader can fix.
[[nodiscard]] std::vector<u8> write_elf64(const Object& object,
                                          Machine machine);

// The x86-64 spelling used by the x86_64 backend.
[[nodiscard]] std::vector<u8> write_elf64_x86_64(const Object& object);

}  // namespace codegen::object
