// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <algorithm>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

#include "codegen/backend.h"
#include "codegen/object/dwarf.h"
#include "codegen/object/elf64.h"
#include "codegen/target.h"
#include "diag/bag.h"
#include "doctest/doctest.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/io/io_util.h"
#include "fpag/io/temp_dir.h"
#include "i18n/language.h"
#include "ir/type.h"
#include "pipeline/build.h"
#include "pipeline/build_plan.h"
#include "pipeline/emit_mode.h"
#include "pipeline/pipeline_context.h"
#include "pipeline/std_select.h"

namespace pipeline {
namespace {

constexpr u16 EM_X86_64 = 62;
constexpr u32 SHT_PROGBITS = 1;
constexpr u32 SHT_SYMTAB = 2;
constexpr u32 SHT_RELA = 4;
constexpr u64 SHF_EXECINSTR = 0x4;
constexpr u32 R_X86_64_PLT32 = 4;
constexpr u8 CALL_REL32_OPCODE = 0xE8;

u16 read16(const std::string& bytes, const u64 at) {
  return static_cast<u16>(static_cast<u8>(bytes[at]) |
                          static_cast<u8>(bytes[at + 1]) << 8);
}

u32 read32(const std::string& bytes, const u64 at) {
  return static_cast<u32>(read16(bytes, at)) |
         static_cast<u32>(read16(bytes, at + 2)) << 16;
}

u64 read64(const std::string& bytes, const u64 at) {
  return static_cast<u64>(read32(bytes, at)) |
         static_cast<u64>(read32(bytes, at + 4)) << 32;
}

struct SectionSpan {
  u64 offset = 0;
  u64 size = 0;
  u32 link = 0;
};

std::optional<SectionSpan> section_of_type(const std::string& bytes,
                                           const u32 type) {
  const u64 shoff = read64(bytes, 0x28);
  const u16 shentsize = read16(bytes, 0x3a);
  const u16 shnum = read16(bytes, 0x3c);
  for (u16 at = 0; at < shnum; ++at) {
    const u64 header = shoff + static_cast<u64>(at) * shentsize;
    if (read32(bytes, header + 4) != type) {
      continue;
    }
    return SectionSpan{read64(bytes, header + 24), read64(bytes, header + 32),
                       read32(bytes, header + 40)};
  }
  return std::nullopt;
}

std::optional<SectionSpan> exec_section(const std::string& bytes) {
  const u64 shoff = read64(bytes, 0x28);
  const u16 shentsize = read16(bytes, 0x3a);
  const u16 shnum = read16(bytes, 0x3c);
  for (u16 at = 0; at < shnum; ++at) {
    const u64 header = shoff + static_cast<u64>(at) * shentsize;
    if (read32(bytes, header + 4) != SHT_PROGBITS ||
        (read64(bytes, header + 8) & SHF_EXECINSTR) == 0) {
      continue;
    }
    return SectionSpan{read64(bytes, header + 24), read64(bytes, header + 32),
                       read32(bytes, header + 40)};
  }
  return std::nullopt;
}

struct RelocCheck {
  u32 of_type = 0;
  bool all_on_call = true;
};

RelocCheck check_relocations(const std::string& bytes,
                             const SectionSpan rela,
                             const u64 text_offset) {
  RelocCheck check;
  for (u64 at = rela.offset; at + 24 <= rela.offset + rela.size; at += 24) {
    if (static_cast<u32>(read64(bytes, at + 8)) != R_X86_64_PLT32) {
      continue;
    }
    ++check.of_type;
    const u64 site = text_offset + read64(bytes, at);
    // The relocation points at the disp32; the opcode is the byte before it.
    if (site == 0 || static_cast<u8>(bytes[site - 1]) != CALL_REL32_OPCODE) {
      check.all_on_call = false;
    }
  }
  return check;
}

u32 undefined_symbols_named(const std::string& bytes, const std::string& name) {
  const std::optional<SectionSpan> symtab = section_of_type(bytes, SHT_SYMTAB);
  if (!symtab.has_value()) {
    return 0;
  }
  const u64 shoff = read64(bytes, 0x28);
  const u16 shentsize = read16(bytes, 0x3a);
  const u64 strtab_header = shoff + static_cast<u64>(symtab->link) * shentsize;
  const u64 strtab = read64(bytes, strtab_header + 24);
  u32 found = 0;
  for (u64 entry = symtab->offset; entry + 24 <= symtab->offset + symtab->size;
       entry += 24) {
    if (read16(bytes, entry + 6) != 0) {
      continue;
    }
    const u64 spelling = strtab + read32(bytes, entry);
    if (bytes.compare(spelling, name.size(), name) == 0 &&
        bytes[spelling + name.size()] == '\0') {
      ++found;
    }
  }
  return found;
}

std::vector<std::string> undefined_symbol_names(const std::string& bytes) {
  std::vector<std::string> names;
  const std::optional<SectionSpan> symtab = section_of_type(bytes, SHT_SYMTAB);
  if (!symtab.has_value()) {
    return names;
  }
  const u64 shoff = read64(bytes, 0x28);
  const u16 shentsize = read16(bytes, 0x3a);
  const u64 strtab_header = shoff + static_cast<u64>(symtab->link) * shentsize;
  const u64 strtab = read64(bytes, strtab_header + 24);
  for (u64 entry = symtab->offset; entry + 24 <= symtab->offset + symtab->size;
       entry += 24) {
    if (read16(bytes, entry + 6) != 0) {
      continue;
    }
    const u64 name_offset = read32(bytes, entry);
    if (name_offset == 0) {
      continue;
    }
    const char* start = bytes.data() + strtab + name_offset;
    const char* end = static_cast<const char*>(
        std::memchr(start, '\0', bytes.size() - (strtab + name_offset)));
    if (end == nullptr) {
      continue;
    }
    names.emplace_back(start, end - start);
  }
  std::sort(names.begin(), names.end());
  return names;
}

}  // namespace

TEST_CASE(
    "An x86_64 external call carries a PLT32 relocation on the call site") {
  io::TempDir dir = io::TempDir::create_unique("alcy_x86_64_extern_test_");
  CHECK(dir.write_file("main.al",
                       "extern \"C\" {\n  fn twice_of(x: i32) -> i32\n}\n\n"
                       "fn main() -> i32 {\n  mut sum := 0\n  unsafe {\n"
                       "    sum = twice_of(21)\n    sum = twice_of(sum)\n  }\n"
                       "  ret sum\n}\n"));

  PipelineContext ctx{i18n::Language::EnUs};
  ctx.backend = codegen::Backend::Direct;
  ctx.target =
      codegen::Target{"x86_64-unknown-linux-gnu", ir::PointerWidth::W64};
  const base::Result<std::string, diag::Reported> built =
      build_single_file(ctx, dir.join("main.al"), dir.join("main.o"),
                        BuildPlan{}, EmitMode::Object, StdSelection{});
  CHECK(built.is_ok());
  if (built.is_err()) {
    return;
  }
  const std::optional<std::string> bytes = io::read_file(dir.join("main.o"));
  CHECK(bytes.has_value());
  if (!bytes.has_value()) {
    return;
  }
  CHECK(bytes->size() >= 0x40);
  CHECK(read16(*bytes, 18) == EM_X86_64);
  const std::optional<SectionSpan> text = exec_section(*bytes);
  const std::optional<SectionSpan> rela = section_of_type(*bytes, SHT_RELA);
  CHECK(text.has_value());
  CHECK(rela.has_value());
  if (!text.has_value() || !rela.has_value()) {
    return;
  }
  const RelocCheck check = check_relocations(*bytes, *rela, text->offset);
  // Two direct calls to twice_of; other PLT32 relocations may exist.
  CHECK(check.of_type >= 2);
  CHECK(check.all_on_call);
  CHECK(undefined_symbols_named(*bytes, "twice_of") == 1);
}

TEST_CASE("An external call resolves to the external's own name") {
  // Regression: per-body symbol ids were kept while the symbol table was
  // concatenated and deduplicated, so relocations named whatever the
  // union held at the per-body index and the linker reported the
  // internal names as undefined.
  io::TempDir dir = io::TempDir::create_unique(
      "alcy_x86_64_unknown_linux_gnu_symbol_names_test_");
  CHECK(dir.write_file(
      "main.al",
      "extern \"C\" {\n  fn puts(s: *u8) -> i32\n}\n\n"
      "fn announcement() -> str {\n  ret \"hello from alcy\"\n}\n\n"
      "fn main() -> i32 {\n"
      "  view := str_bytes(announcement())\n"
      "  ret unsafe { puts(unsafe { slice_at(view, 0) } as *u8) }\n"
      "}\n"));

  PipelineContext ctx{i18n::Language::EnUs};
  ctx.backend = codegen::Backend::Direct;
  ctx.target =
      codegen::Target{"x86_64-unknown-linux-gnu", ir::PointerWidth::W64};
  const base::Result<std::string, diag::Reported> built =
      build_single_file(ctx, dir.join("main.al"), dir.join("main.o"),
                        BuildPlan{}, EmitMode::Object, full_std_selection());
  CHECK(built.is_ok());
  if (built.is_err()) {
    return;
  }
  const std::optional<std::string> bytes = io::read_file(dir.join("main.o"));
  CHECK(bytes.has_value());
  if (!bytes.has_value()) {
    return;
  }
  const std::vector<std::string> undefined = undefined_symbol_names(*bytes);
  CHECK(undefined == std::vector<std::string>{"puts"});
}

TEST_CASE("The ELF writer gives each relocated section its own table") {
  codegen::object::Object object;
  object.sections.push_back(
      codegen::object::Section{.name = ".text",
                               .bytes = {0x90, 0x90, 0xc3},
                               .align = 16,
                               .exec = true,
                               .alloc = true});
  object.sections.push_back(codegen::object::Section{
      .name = ".debug_line", .bytes = {0x01, 0x02}, .align = 1});
  object.symbols.push_back(
      codegen::object::Symbol{.name = "target_func",
                              .section = 0,
                              .offset = 0,
                              .size = 3,
                              .type = codegen::object::SymbolType::Func});
  object.relocations.push_back(
      codegen::object::Relocation{.section = 0,
                                  .offset = 0,
                                  .type = R_X86_64_PLT32,
                                  .symbol = "target_func"});
  object.relocations.push_back(codegen::object::Relocation{
      .section = 1, .offset = 0, .type = 1, .symbol = "target_func"});
  const std::vector<u8> bytes = codegen::object::write_elf64_x86_64(object);
  const std::string view(bytes.begin(), bytes.end());
  const u64 shoff = read64(view, 0x28);
  const u16 shnum = read16(view, 0x3c);
  u32 rela_tables = 0;
  bool text_table = false;
  bool debug_table = false;
  for (u16 at = 0; at < shnum; ++at) {
    const u64 header = shoff + static_cast<u64>(at) * 64;
    if (read32(view, header + 4) != SHT_RELA) {
      continue;
    }
    ++rela_tables;
    // sh_info is the header index of the section the table relocates:
    // `.text` is header 1, `.debug_line` header 2.
    const u32 target = read32(view, header + 44);
    const u64 size = read64(view, header + 32);
    CHECK(size == 24);
    text_table = text_table || target == 1;
    debug_table = debug_table || target == 2;
  }
  CHECK(rela_tables == 2);
  CHECK(text_table);
  CHECK(debug_table);
}

TEST_CASE("The DWARF builder writes a readable line program") {
  codegen::object::DebugInfo info;
  info.files = {"src/main.al", "src/lib.al"};
  info.abs_reloc_type = 1;
  codegen::object::DebugFunction fn;
  fn.symbol = "fn_sym";
  fn.name = "main";
  fn.offset = 16;
  fn.size = 32;
  fn.decl_file = 0;
  fn.decl_line = 3;
  fn.rows = {
      codegen::object::DebugLineRow{
          .offset = 0, .file = 0, .line = 3, .column = 1},
      codegen::object::DebugLineRow{
          .offset = 4, .file = 0, .line = 4, .column = 3},
      codegen::object::DebugLineRow{
          .offset = 9, .file = 1, .line = 7, .column = 2},
  };
  info.functions = {fn};
  const codegen::object::DebugSections sections =
      codegen::object::build_debug_sections(info, 0, 1, 3);
  CHECK(sections.line.name == ".debug_line");
  CHECK(sections.info.name == ".debug_info");
  CHECK(sections.abbrev.name == ".debug_abbrev");
  CHECK(std::string(sections.info.bytes.begin(), sections.info.bytes.end())
            .find("main") != std::string::npos);

  // Decode the line program the way a reader does, resolving the
  // set-address operand through the relocation that fills it.
  const std::vector<u8>& bytes = sections.line.bytes;
  const auto uleb_at = [&bytes](usize& at) {
    u64 value = 0;
    u32 shift = 0;
    for (;;) {
      const u8 byte = bytes[at++];
      value |= static_cast<u64>(byte & 0x7f) << shift;
      if ((byte & 0x80) == 0) {
        return value;
      }
      shift += 7;
    }
  };
  const auto sleb_at = [&bytes](usize& at) {
    i64 value = 0;
    u32 shift = 0;
    for (;;) {
      const u8 byte = bytes[at++];
      value |= static_cast<i64>(byte & 0x7f) << shift;
      shift += 7;
      if ((byte & 0x80) == 0) {
        if ((byte & 0x40) != 0) {
          value |= -1LL << shift;
        }
        return value;
      }
    }
  };
  CHECK(read16(std::string(bytes.begin(), bytes.end()), 4) == 5);
  const u32 header_length = read32(std::string(bytes.begin(), bytes.end()), 8);
  usize at = 12 + header_length;
  u64 address = 0;
  u32 line = 1;
  u32 file = 0;
  struct Row {
    u64 address;
    u32 line;
    u32 file;
  };
  std::vector<Row> rows;
  while (at < bytes.size()) {
    const u8 opcode = bytes[at++];
    if (opcode == 0) {
      const u64 length = uleb_at(at);
      const usize end = at + length;
      const u8 sub = bytes[at++];
      if (sub == 2) {
        address = 0;
        for (const codegen::object::Relocation& reloc : sections.relocations) {
          if (reloc.section == 1 && reloc.offset == at) {
            address = static_cast<u64>(reloc.addend);
          }
        }
        at += 8;
      } else if (sub == 1) {
        line = 1;
        file = 0;
      }
      at = end;
      continue;
    }
    if (opcode >= 13) {
      const u32 advance = opcode - 13;
      address += advance / 14;
      line += advance % 14;
      rows.push_back(Row{address, line, file});
      continue;
    }
    switch (opcode) {
      case 1: rows.push_back(Row{address, line, file}); break;
      case 2: address += uleb_at(at); break;
      case 3:
        line = static_cast<u32>(static_cast<i64>(line) + sleb_at(at));
        break;
      case 4: file = static_cast<u32>(uleb_at(at)); break;
      case 5: (void)uleb_at(at); break;
      default: break;
    }
  }
  CHECK(rows.size() >= 3);
  if (rows.size() >= 3) {
    // The set-address relocation carries the function's symbol with
    // a zero addend: its value already is the function's offset.
    CHECK(rows[0].address == 0);
    CHECK(rows[0].line == 3);
    CHECK(rows[0].file == 0);
    CHECK(rows[1].address == 4);
    CHECK(rows[1].line == 4);
    CHECK(rows[2].address == 9);
    CHECK(rows[2].line == 7);
    CHECK(rows[2].file == 1);
  }
}

}  // namespace pipeline
