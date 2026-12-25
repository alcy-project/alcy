// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <algorithm>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

#include "codegen/backend.h"
#include "codegen/target.h"
#include "diag/bag.h"
#include "diag/diagnostic.h"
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

constexpr u16 EM_AARCH64 = 183;
constexpr u32 SHT_PROGBITS = 1;
constexpr u32 SHT_SYMTAB = 2;
constexpr u32 SHT_RELA = 4;
constexpr u64 SHF_EXECINSTR = 0x4;
constexpr u32 R_AARCH64_CALL26 = 283;
constexpr u32 BL_MASK = 0xFC000000u;
constexpr u32 BL_OPCODE = 0x94000000u;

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
  bool all_on_bl = true;
};

RelocCheck check_relocations(const std::string& bytes,
                             const SectionSpan rela,
                             const u64 text_offset) {
  RelocCheck check;
  for (u64 at = rela.offset; at + 24 <= rela.offset + rela.size; at += 24) {
    if (static_cast<u32>(read64(bytes, at + 8)) != R_AARCH64_CALL26) {
      continue;
    }
    ++check.of_type;
    const u64 word_at = text_offset + read64(bytes, at);
    if ((read32(bytes, word_at) & BL_MASK) != BL_OPCODE) {
      check.all_on_bl = false;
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

TEST_CASE("An aarch64 external call carries its relocation on the bl word") {
  io::TempDir dir = io::TempDir::create_unique("alcy_aarch64_extern_test_");
  CHECK(dir.write_file("main.al",
                       "extern \"C\" {\n  fn twice_of(x: i32) -> i32\n}\n\n"
                       "fn main() -> i32 {\n  mut sum := 0\n  unsafe {\n"
                       "    sum = twice_of(21)\n    sum = twice_of(sum)\n  }\n"
                       "  ret sum\n}\n"));

  PipelineContext ctx{i18n::Language::EnUs};
  ctx.backend = codegen::Backend::Direct;
  ctx.target =
      codegen::Target{"aarch64-unknown-linux-gnu", ir::PointerWidth::W64};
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
  CHECK(read16(*bytes, 18) == EM_AARCH64);
  const std::optional<SectionSpan> text = exec_section(*bytes);
  const std::optional<SectionSpan> rela = section_of_type(*bytes, SHT_RELA);
  CHECK(text.has_value());
  CHECK(rela.has_value());
  if (!text.has_value() || !rela.has_value()) {
    return;
  }
  const RelocCheck check = check_relocations(*bytes, *rela, text->offset);
  CHECK(check.of_type == 2);
  CHECK(check.all_on_bl);
  CHECK(undefined_symbols_named(*bytes, "twice_of") == 1);
}

TEST_CASE("An external call resolves to the external's own name") {
  // Regression: per-body symbol ids were kept while the symbol table was
  // concatenated and deduplicated, so relocations named whatever the
  // union held at the per-body index and the linker reported the
  // internal names as undefined.
  io::TempDir dir = io::TempDir::create_unique(
      "alcy_aarch64_unknown_linux_gnu_symbol_names_test_");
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
      codegen::Target{"aarch64-unknown-linux-gnu", ir::PointerWidth::W64};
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

TEST_CASE("An asm block in the whitelist reaches the object") {
  io::TempDir dir = io::TempDir::create_unique("alcy_aarch64_asm_nop_test_");
  CHECK(dir.write_file("main.al",
                       "fn main() -> i32 {\n"
                       "  unsafe {\n"
                       "    _ := asm(\"nop\")\n"
                       "  }\n"
                       "  ret 0\n"
                       "}\n"));

  PipelineContext ctx{i18n::Language::EnUs};
  ctx.backend = codegen::Backend::Direct;
  ctx.target =
      codegen::Target{"aarch64-unknown-linux-gnu", ir::PointerWidth::W64};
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
  const std::optional<SectionSpan> text = exec_section(*bytes);
  CHECK(text.has_value());
  if (!text.has_value()) {
    return;
  }
  // The generic nop, 0xD503201F little-endian, is the only encoding of it
  // the emitter knows.
  bool found = false;
  for (u64 at = text->offset; at + 4 <= text->offset + text->size; at += 4) {
    if (read32(*bytes, at) == 0xD503201Fu) {
      found = true;
      break;
    }
  }
  CHECK(found);
}

TEST_CASE("An asm instruction outside the whitelist is refused") {
  io::TempDir dir = io::TempDir::create_unique("alcy_aarch64_asm_eret_test_");
  CHECK(dir.write_file("main.al",
                       "fn main() -> i32 {\n"
                       "  unsafe {\n"
                       "    _ := asm(\"eret\")\n"
                       "  }\n"
                       "  ret 0\n"
                       "}\n"));

  PipelineContext ctx{i18n::Language::EnUs};
  ctx.backend = codegen::Backend::Direct;
  ctx.target =
      codegen::Target{"aarch64-unknown-linux-gnu", ir::PointerWidth::W64};
  const base::Result<std::string, diag::Reported> built =
      build_single_file(ctx, dir.join("main.al"), dir.join("main.o"),
                        BuildPlan{}, EmitMode::Object, full_std_selection());
  CHECK(built.is_err());
  bool saw = false;
  for (u32 i = 0; i < ctx.bag.size(); ++i) {
    const diag::Diagnostic* diagnostic = ctx.bag.at(i);
    if (diagnostic != nullptr &&
        diagnostic->message.find("eret") != std::string_view::npos) {
      saw = true;
    }
  }
  CHECK(saw);
}

}  // namespace pipeline
