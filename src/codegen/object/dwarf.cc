// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "codegen/object/dwarf.h"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "codegen/object/elf64.h"

namespace codegen::object {

namespace {

void put16(std::vector<u8>& out, const u16 value) {
  out.push_back(static_cast<u8>(value));
  out.push_back(static_cast<u8>(value >> 8));
}

void put32(std::vector<u8>& out, const u32 value) {
  out.push_back(static_cast<u8>(value));
  out.push_back(static_cast<u8>(value >> 8));
  out.push_back(static_cast<u8>(value >> 16));
  out.push_back(static_cast<u8>(value >> 24));
}

void put64(std::vector<u8>& out, const u64 value) {
  for (u32 at = 0; at < 8; ++at) {
    out.push_back(static_cast<u8>(value >> (at * 8)));
  }
}

void putuleb(std::vector<u8>& out, u64 value) {
  do {
    u8 byte = static_cast<u8>(value & 0x7f);
    value >>= 7;
    if (value != 0) {
      byte = static_cast<u8>(byte | 0x80);
    }
    out.push_back(byte);
  } while (value != 0);
}

void putsleb(std::vector<u8>& out, i64 value) {
  bool more = true;
  while (more) {
    u8 byte = static_cast<u8>(value & 0x7f);
    value >>= 7;
    const bool sign_bit_set = (byte & 0x40) != 0;
    if ((value == 0 && !sign_bit_set) || (value == -1 && sign_bit_set)) {
      more = false;
    } else {
      byte = static_cast<u8>(byte | 0x80);
    }
    out.push_back(byte);
  }
}

void putstr(std::vector<u8>& out, std::string_view text) {
  out.insert(out.end(), text.begin(), text.end());
  out.push_back(0);
}

// Splits a written path into its directory and base name. A path
// with no separator sits in the implicit `.` directory.
std::pair<std::string_view, std::string_view> split_path(
    std::string_view path) {
  const usize slash = path.rfind('/');
  if (slash == std::string_view::npos) {
    return {".", path};
  }
  return {path.substr(0, slash == 0 ? 1 : slash), path.substr(slash + 1)};
}

constexpr u8 DW_FORM_ADDR = 0x01;
constexpr u8 DW_FORM_DATA2 = 0x05;
constexpr u8 DW_FORM_DATA8 = 0x07;
constexpr u8 DW_FORM_STRING = 0x08;
constexpr u8 DW_FORM_UDATA = 0x0f;
constexpr u8 DW_FORM_SEC_OFFSET = 0x17;
constexpr u8 DW_FORM_FLAG_PRESENT = 0x19;

constexpr u16 DW_TAG_COMPILE_UNIT = 0x11;
constexpr u16 DW_TAG_SUBPROGRAM = 0x2e;

constexpr u16 DW_AT_NAME = 0x03;
constexpr u16 DW_AT_LOW_PC = 0x11;
constexpr u16 DW_AT_HIGH_PC = 0x12;
constexpr u16 DW_AT_LANGUAGE = 0x13;
constexpr u16 DW_AT_DECL_FILE = 0x3a;
constexpr u16 DW_AT_DECL_LINE = 0x3b;
constexpr u16 DW_AT_EXTERNAL = 0x3f;
constexpr u16 DW_AT_STMT_LIST = 0x10;
constexpr u16 DW_AT_COMP_DIR = 0x1b;
constexpr u16 DW_AT_PRODUCER = 0x25;

constexpr u8 DW_FORM_DATA1 = 0x0b;
constexpr u8 DW_FORM_BLOCK1 = 0x0a;
constexpr u8 DW_FORM_SDATA = 0x0d;
constexpr u8 DW_FORM_REF4 = 0x13;
constexpr u8 DW_FORM_EXPRLOC = 0x18;
constexpr u16 DW_AT_BYTE_SIZE = 0x0b;
constexpr u16 DW_AT_ENCODING = 0x3e;
constexpr u16 DW_AT_TYPE = 0x49;
constexpr u16 DW_AT_DATA_MEMBER_LOCATION = 0x38;
constexpr u16 DW_AT_CONST_VALUE = 0x1c;
constexpr u16 DW_AT_COUNT = 0x37;
constexpr u16 DW_AT_LOWER_BOUND = 0x22;
constexpr u16 DW_AT_FRAME_BASE = 0x40;
constexpr u16 DW_AT_LOCATION = 0x02;
constexpr u8 CODE_CU = 1;
constexpr u8 CODE_SUBPROGRAM = 2;
constexpr u8 CODE_CU_BARE = 3;
constexpr u8 CODE_SUBPROGRAM_EXTERNAL = 4;
constexpr u8 CODE_LEXICAL_BLOCK = 20;
constexpr u16 DW_TAG_LEXICAL_BLOCK = 0x0b;

void abbrev_entry(std::vector<u8>& out,
                  u8 code,
                  u16 tag,
                  bool children,
                  const std::vector<std::pair<u16, u8>>& attrs) {
  putuleb(out, code);
  putuleb(out, tag);
  out.push_back(children ? 1 : 0);
  for (const auto& [attr, form] : attrs) {
    putuleb(out, attr);
    putuleb(out, form);
  }
  putuleb(out, 0);
  putuleb(out, 0);
}

}  // namespace

DebugSections build_debug_sections(const DebugInfo& info,
                                   u32 text_section,
                                   u32 line_section,
                                   u32 info_section) {
  (void)text_section;
  DebugSections out;
  out.line = Section{.name = ".debug_line", .bytes = {}, .align = 1};
  out.abbrev = Section{.name = ".debug_abbrev", .bytes = {}, .align = 1};
  out.info = Section{.name = ".debug_info", .bytes = {}, .align = 8};

  // Directories: entry 0 is the implicit `.`, then each file's own
  // directory in first-use order.
  std::vector<std::string> directories{"."};
  std::vector<u32> file_dir(info.files.size(), 0);
  std::vector<std::string_view> file_base(info.files.size());
  for (usize i = 0; i < info.files.size(); ++i) {
    const auto [dir, base] = split_path(info.files[i]);
    file_base[i] = base;
    const auto found = std::find(directories.begin(), directories.end(), dir);
    if (found == directories.end()) {
      file_dir[i] = static_cast<u32>(directories.size());
      directories.emplace_back(dir);
    } else {
      file_dir[i] = static_cast<u32>(found - directories.begin());
    }
  }

  std::vector<u8>& line = out.line.bytes;
  const usize length_at = line.size();
  put32(line, 0);
  put16(line, 5);
  line.push_back(8);
  line.push_back(0);
  const usize header_length_at = line.size();
  put32(line, 0);
  line.push_back(1);
  line.push_back(1);
  line.push_back(1);
  line.push_back(static_cast<u8>(-5));
  line.push_back(14);
  line.push_back(13);
  for (const u8 length : {0, 1, 1, 1, 1, 0, 0, 0, 1, 0, 0, 1}) {
    line.push_back(length);
  }
  line.push_back(1);
  putuleb(line, 1);
  putuleb(line, DW_FORM_STRING);
  putuleb(line, directories.size());
  for (const std::string& dir : directories) {
    putstr(line, dir);
  }
  line.push_back(2);
  putuleb(line, 1);
  putuleb(line, DW_FORM_STRING);
  putuleb(line, 2);
  putuleb(line, DW_FORM_UDATA);
  putuleb(line, info.files.size());
  for (usize i = 0; i < info.files.size(); ++i) {
    putstr(line, file_base[i]);
    putuleb(line, file_dir[i]);
  }
  const u32 header_length =
      static_cast<u32>(line.size() - (header_length_at + 4));
  for (usize at = 0; at < 4; ++at) {
    line[header_length_at + at] = static_cast<u8>(header_length >> (at * 8));
  }

  const auto put_addr = [&](std::vector<u8>& into, u32 into_section,
                            const std::string& symbol, i64 addend) {
    out.relocations.push_back(Relocation{
        .section = into_section,
        .offset = static_cast<u64>(into.size()),
        .type = info.abs_reloc_type,
        .symbol = symbol,
        .addend = addend,
    });
    put64(into, 0);
  };

  for (const DebugFunction& function : info.functions) {
    line.push_back(0);
    putuleb(line, 9);
    line.push_back(2);
    // The symbol's value already carries the function's offset; the
    // relocation only rebases it.
    put_addr(line, line_section, function.symbol, 0);
    u64 current = 0;
    u32 current_line = 1;
    // No file yet: the first row always names its file explicitly,
    // because readers disagree on the initial file register.
    u32 current_file = ~0u;
    u32 current_column = 0;
    for (const DebugLineRow& row : function.rows) {
      if (row.file >= info.files.size() || row.line == 0) {
        continue;
      }
      if (row.file != current_file) {
        line.push_back(4);
        putuleb(line, row.file);
        current_file = row.file;
      }
      if (row.line != current_line) {
        line.push_back(3);
        putsleb(line,
                static_cast<i64>(row.line) - static_cast<i64>(current_line));
        current_line = row.line;
      }
      if (row.column != current_column) {
        line.push_back(5);
        putuleb(line, row.column);
        current_column = row.column;
      }
      if (row.offset > current) {
        line.push_back(2);
        putuleb(line, row.offset - current);
        current = row.offset;
      }
      line.push_back(1);
    }
    if (function.size > current) {
      line.push_back(2);
      putuleb(line, function.size - current);
    }
    line.push_back(0);
    putuleb(line, 1);
    line.push_back(1);
  }
  const u32 total_length = static_cast<u32>(line.size() - length_at - 4);
  for (usize at = 0; at < 4; ++at) {
    line[length_at + at] = static_cast<u8>(total_length >> (at * 8));
  }

  std::vector<u8>& abbrev = out.abbrev.bytes;
  const bool bare = info.functions.empty();
  if (bare) {
    abbrev_entry(abbrev, CODE_CU_BARE, DW_TAG_COMPILE_UNIT, true,
                 {{DW_AT_PRODUCER, DW_FORM_STRING},
                  {DW_AT_LANGUAGE, DW_FORM_DATA2},
                  {DW_AT_NAME, DW_FORM_STRING},
                  {DW_AT_COMP_DIR, DW_FORM_STRING},
                  {DW_AT_STMT_LIST, DW_FORM_SEC_OFFSET}});
  } else {
    abbrev_entry(abbrev, CODE_CU, DW_TAG_COMPILE_UNIT, true,
                 {{DW_AT_PRODUCER, DW_FORM_STRING},
                  {DW_AT_LANGUAGE, DW_FORM_DATA2},
                  {DW_AT_NAME, DW_FORM_STRING},
                  {DW_AT_COMP_DIR, DW_FORM_STRING},
                  {DW_AT_STMT_LIST, DW_FORM_SEC_OFFSET},
                  {DW_AT_LOW_PC, DW_FORM_ADDR},
                  {DW_AT_HIGH_PC, DW_FORM_ADDR}});
  }
  abbrev_entry(abbrev, CODE_SUBPROGRAM, DW_TAG_SUBPROGRAM, false,
               {{DW_AT_NAME, DW_FORM_STRING},
                {DW_AT_DECL_FILE, DW_FORM_UDATA},
                {DW_AT_DECL_LINE, DW_FORM_UDATA},
                {DW_AT_LOW_PC, DW_FORM_ADDR},
                {DW_AT_HIGH_PC, DW_FORM_DATA8}});
  abbrev_entry(abbrev, CODE_SUBPROGRAM_EXTERNAL, DW_TAG_SUBPROGRAM, false,
               {{DW_AT_NAME, DW_FORM_STRING},
                {DW_AT_DECL_FILE, DW_FORM_UDATA},
                {DW_AT_DECL_LINE, DW_FORM_UDATA},
                {DW_AT_LOW_PC, DW_FORM_ADDR},
                {DW_AT_HIGH_PC, DW_FORM_DATA8},
                {DW_AT_EXTERNAL, DW_FORM_FLAG_PRESENT}});

  abbrev_entry(abbrev, 5, 0x24, false,
               {{DW_AT_NAME, DW_FORM_STRING},
                {DW_AT_BYTE_SIZE, DW_FORM_UDATA},
                {DW_AT_ENCODING, DW_FORM_DATA1}});
  abbrev_entry(abbrev, 6, 0x0f, false,
               {{DW_AT_BYTE_SIZE, DW_FORM_UDATA}, {DW_AT_TYPE, DW_FORM_REF4}});
  abbrev_entry(
      abbrev, 7, 0x13, true,
      {{DW_AT_NAME, DW_FORM_STRING}, {DW_AT_BYTE_SIZE, DW_FORM_UDATA}});
  abbrev_entry(abbrev, 8, 0x0d, false,
               {{DW_AT_NAME, DW_FORM_STRING},
                {DW_AT_DATA_MEMBER_LOCATION, DW_FORM_UDATA},
                {DW_AT_TYPE, DW_FORM_REF4}});
  abbrev_entry(abbrev, 9, 0x04, true,
               {{DW_AT_NAME, DW_FORM_STRING},
                {DW_AT_BYTE_SIZE, DW_FORM_UDATA},
                {DW_AT_TYPE, DW_FORM_REF4}});
  abbrev_entry(
      abbrev, 10, 0x28, false,
      {{DW_AT_NAME, DW_FORM_STRING}, {DW_AT_CONST_VALUE, DW_FORM_SDATA}});
  abbrev_entry(abbrev, 11, 0x01, true,
               {{DW_AT_BYTE_SIZE, DW_FORM_UDATA}, {DW_AT_TYPE, DW_FORM_REF4}});
  abbrev_entry(
      abbrev, 12, 0x21, false,
      {{DW_AT_COUNT, DW_FORM_UDATA}, {DW_AT_LOWER_BOUND, DW_FORM_DATA1}});
  abbrev_entry(abbrev, 13, 0x15, true, {{DW_AT_TYPE, DW_FORM_REF4}});
  abbrev_entry(abbrev, 14, 0x05, false, {{DW_AT_TYPE, DW_FORM_REF4}});
  abbrev_entry(abbrev, 19, 0x3b, false, {{DW_AT_NAME, DW_FORM_STRING}});
  abbrev_entry(abbrev, 15, DW_TAG_SUBPROGRAM, true,
               {{DW_AT_NAME, DW_FORM_STRING},
                {DW_AT_DECL_FILE, DW_FORM_UDATA},
                {DW_AT_DECL_LINE, DW_FORM_UDATA},
                {DW_AT_TYPE, DW_FORM_REF4},
                {DW_AT_FRAME_BASE, DW_FORM_BLOCK1},
                {DW_AT_LOW_PC, DW_FORM_ADDR},
                {DW_AT_HIGH_PC, DW_FORM_DATA8}});
  abbrev_entry(abbrev, 16, DW_TAG_SUBPROGRAM, true,
               {{DW_AT_NAME, DW_FORM_STRING},
                {DW_AT_DECL_FILE, DW_FORM_UDATA},
                {DW_AT_DECL_LINE, DW_FORM_UDATA},
                {DW_AT_TYPE, DW_FORM_REF4},
                {DW_AT_FRAME_BASE, DW_FORM_BLOCK1},
                {DW_AT_LOW_PC, DW_FORM_ADDR},
                {DW_AT_HIGH_PC, DW_FORM_DATA8},
                {DW_AT_EXTERNAL, DW_FORM_FLAG_PRESENT}});
  abbrev_entry(abbrev, 17, 0x05, false,
               {{DW_AT_NAME, DW_FORM_STRING},
                {DW_AT_DECL_FILE, DW_FORM_UDATA},
                {DW_AT_DECL_LINE, DW_FORM_UDATA},
                {DW_AT_TYPE, DW_FORM_REF4},
                {DW_AT_LOCATION, DW_FORM_EXPRLOC}});
  abbrev_entry(abbrev, CODE_LEXICAL_BLOCK, DW_TAG_LEXICAL_BLOCK, true,
               {{DW_AT_DECL_FILE, DW_FORM_UDATA},
                {DW_AT_DECL_LINE, DW_FORM_UDATA},
                {DW_AT_LOW_PC, DW_FORM_ADDR},
                {DW_AT_HIGH_PC, DW_FORM_DATA8}});
  abbrev_entry(abbrev, 18, 0x34, false,
               {{DW_AT_NAME, DW_FORM_STRING},
                {DW_AT_DECL_FILE, DW_FORM_UDATA},
                {DW_AT_DECL_LINE, DW_FORM_UDATA},
                {DW_AT_TYPE, DW_FORM_REF4},
                {DW_AT_LOCATION, DW_FORM_EXPRLOC}});
  abbrev.push_back(0);

  const bool full = !info.types.empty();

  // Only the types a variable or a signature names, and what they
  // reach, earn a record: the rest of the storage's type table is
  // the standard library's bulk, not this program's.
  std::vector<char> type_used(info.types.size(), 0);
  if (full) {
    std::vector<u32> work;
    const auto seed = [&work](u32 type) {
      if (type != ~0u) {
        work.push_back(type);
      }
    };
    for (const DebugVariableInfo& var : info.variables) {
      seed(var.type);
    }
    for (const DebugFunction& function : info.functions) {
      seed(function.signature_type);
    }
    while (!work.empty()) {
      const u32 at = work.back();
      work.pop_back();
      if (at >= info.types.size() || type_used[at] != 0) {
        continue;
      }
      type_used[at] = 1;
      const DebugType& type = info.types[at];
      switch (type.kind) {
        case DebugType::Kind::Pointer:
        case DebugType::Kind::Array:
        case DebugType::Kind::Enumeration: seed(type.base); break;
        case DebugType::Kind::Struct:
          for (const DebugType::Member& member : type.members) {
            seed(member.type);
          }
          break;
        case DebugType::Kind::Subroutine:
          for (const u32 param : type.params) {
            seed(param);
          }
          break;
        case DebugType::Kind::Basic:
        case DebugType::Kind::Unspecified: break;
      }
    }
  }

  // Each type encodes into its own buffer first, so references can
  // be patched once every DIE's offset is known.
  struct RefPatch {
    usize buffer;
    usize at;
    u32 target;
  };
  std::vector<std::vector<u8>> type_buffers(info.types.size());
  std::vector<RefPatch> patches;
  const auto put_ref = [&patches](std::vector<u8>& into, usize buffer,
                                  u32 target) {
    patches.push_back(RefPatch{buffer, into.size(), target});
    put32(into, 0);
  };
  for (usize ti = 0; ti < info.types.size(); ++ti) {
    if (!type_used[ti]) {
      continue;
    }
    const DebugType& type = info.types[ti];
    std::vector<u8>& buf = type_buffers[ti];
    switch (type.kind) {
      case DebugType::Kind::Unspecified:
        putuleb(buf, 19);
        putstr(buf, type.name);
        break;
      case DebugType::Kind::Basic:
        putuleb(buf, 5);
        putstr(buf, type.name);
        putuleb(buf, type.size_bits / 8);
        buf.push_back(type.encoding);
        break;
      case DebugType::Kind::Pointer:
        putuleb(buf, 6);
        putuleb(buf, type.size_bits / 8);
        put_ref(buf, ti, type.base);
        break;
      case DebugType::Kind::Struct: {
        putuleb(buf, 7);
        putstr(buf, type.name);
        putuleb(buf, type.size_bits / 8);
        for (const DebugType::Member& member : type.members) {
          putuleb(buf, 8);
          putstr(buf, member.name);
          putuleb(buf, member.offset_bits / 8);
          put_ref(buf, ti, member.type);
        }
        buf.push_back(0);
        break;
      }
      case DebugType::Kind::Enumeration: {
        putuleb(buf, 9);
        putstr(buf, type.name);
        putuleb(buf, type.size_bits / 8);
        put_ref(buf, ti, type.base);
        for (const DebugType::Enumerator& enumerator : type.enumerators) {
          putuleb(buf, 10);
          putstr(buf, enumerator.name);
          putsleb(buf, enumerator.value);
        }
        buf.push_back(0);
        break;
      }
      case DebugType::Kind::Array: {
        putuleb(buf, 11);
        putuleb(buf, type.size_bits / 8);
        put_ref(buf, ti, type.base);
        putuleb(buf, 12);
        putuleb(buf, type.count);
        buf.push_back(0);
        buf.push_back(0);
        break;
      }
      case DebugType::Kind::Subroutine: {
        putuleb(buf, 13);
        if (!type.params.empty()) {
          put_ref(buf, ti, type.params.front());
        } else {
          put32(buf, 0);
        }
        for (usize at = 1; at < type.params.size(); ++at) {
          putuleb(buf, 14);
          put_ref(buf, ti, type.params[at]);
        }
        buf.push_back(0);
        break;
      }
    }
  }

  std::vector<u8>& bytes = out.info.bytes;
  const usize unit_length_at = bytes.size();
  put32(bytes, 0);
  put16(bytes, 5);
  bytes.push_back(1);
  bytes.push_back(8);
  put32(bytes, 0);
  putuleb(bytes, bare ? CODE_CU_BARE : CODE_CU);
  putstr(bytes, "alcy");
  put16(bytes, 12);
  putstr(bytes, info.files.empty() ? std::string_view{} : info.files.front());
  putstr(bytes, ".");
  put32(bytes, 0);
  if (!bare) {
    const DebugFunction& first = info.functions.front();
    put_addr(bytes, info_section, first.symbol, 0);
    const DebugFunction& last = info.functions.back();
    put_addr(bytes, info_section, last.symbol,
             static_cast<i64>(last.offset + last.size));
  }

  // Patch targets are offsets from the start of the .debug_info
  // section, which is where the compile unit begins.
  std::vector<u32> type_offset(info.types.size(), 0);
  for (usize ti = 0; ti < type_buffers.size(); ++ti) {
    type_offset[ti] = static_cast<u32>(bytes.size());
    bytes.insert(bytes.end(), type_buffers[ti].begin(), type_buffers[ti].end());
  }
  const auto apply_patch = [&bytes, &type_offset](usize at, u32 target) {
    const u32 value = target < type_offset.size() ? type_offset[target] : 0;
    for (usize k = 0; k < 4; ++k) {
      bytes[at + k] = static_cast<u8>(value >> (k * 8));
    }
  };
  for (const RefPatch& patch : patches) {
    const u32 base = type_offset[patch.buffer];
    apply_patch(base + patch.at, patch.target);
  }

  for (const auto& function : info.functions) {
    const usize fn_index =
        static_cast<usize>(&function - info.functions.data());
    if (full) {
      putuleb(bytes, function.external ? 16 : 15);
    } else {
      putuleb(bytes,
              function.external ? CODE_SUBPROGRAM_EXTERNAL : CODE_SUBPROGRAM);
    }
    putstr(bytes, function.name);
    putuleb(bytes, function.decl_file);
    putuleb(bytes, function.decl_line);
    if (full) {
      if (function.signature_type != ~0u) {
        const usize at = bytes.size();
        put32(bytes, 0);
        apply_patch(at, function.signature_type);
      } else {
        put32(bytes, 0);
      }
      // The frame base is the CFA; offsets ride from it.
      std::vector<u8> expr;
      expr.push_back(0x9c);
      bytes.push_back(static_cast<u8>(expr.size()));
      bytes.insert(bytes.end(), expr.begin(), expr.end());
    }
    put_addr(bytes, info_section, function.symbol, 0);
    put64(bytes, function.size);
    if (full) {
      const auto variable_die = [&](const DebugVariableInfo& var, bool formal) {
        putuleb(bytes, formal ? 17 : 18);
        putstr(bytes, var.name);
        putuleb(bytes, var.decl_file);
        putuleb(bytes, var.decl_line);
        const usize at = bytes.size();
        put32(bytes, 0);
        apply_patch(at, var.type);
        std::vector<u8> loc;
        loc.push_back(0x91);
        putsleb(loc, var.fbreg_offset);
        putuleb(bytes, loc.size());
        bytes.insert(bytes.end(), loc.begin(), loc.end());
      };
      // The children of one scope: its own bindings first, then the
      // blocks nested in it, each with theirs. A block's DIE carries
      // its range, which is what the debugger reads its extent from.
      const auto write_scope_children = [&](auto&& self, u32 scope) -> void {
        for (const DebugVariableInfo& var : info.variables) {
          if (var.function == fn_index && var.is_param == (scope == ~0u) &&
              var.scope == scope) {
            variable_die(var, var.is_param);
          }
        }
        for (u32 child = 0; child < function.blocks.size(); ++child) {
          if (function.blocks[child].parent != scope) {
            continue;
          }
          const DebugBlockInfo& block = function.blocks[child];
          putuleb(bytes, CODE_LEXICAL_BLOCK);
          putuleb(bytes, block.decl_file);
          putuleb(bytes, block.decl_line);
          put_addr(bytes, info_section, function.symbol,
                   static_cast<i64>(block.offset));
          put64(bytes, block.size);
          self(self, child);
          bytes.push_back(0);
        }
      };
      write_scope_children(write_scope_children, ~0u);
      for (const DebugVariableInfo& var : info.variables) {
        if (var.function == fn_index && !var.is_param && var.scope == ~0u) {
          variable_die(var, false);
        }
      }
      // The full subprogram abbrev declares children, so the DIE
      // closes even when nothing landed inside it - a body without
      // recorded bindings would otherwise swallow every function
      // after it.
      bytes.push_back(0);
    }
  }
  bytes.push_back(0);
  const u32 unit_length = static_cast<u32>(bytes.size() - unit_length_at - 4);
  for (usize at = 0; at < 4; ++at) {
    bytes[unit_length_at + at] = static_cast<u8>(unit_length >> (at * 8));
  }
  return out;
}

std::pair<Section, std::vector<Relocation>> build_eh_frame(
    const std::vector<EhFunction>& functions,
    const EhFrameShape& shape,
    u32 abs_reloc_type,
    u32 section_index) {
  Section out{.name = ".eh_frame", .bytes = {}, .align = 8};
  std::vector<u8>& bytes = out.bytes;
  std::vector<Relocation> relocations;

  const auto pad8 = [&bytes]() {
    while (bytes.size() % 8 != 0) {
      bytes.push_back(0);
    }
  };
  const auto def_cfa = [&bytes](u32 reg, u64 offset) {
    bytes.push_back(0x0c);
    putuleb(bytes, reg);
    putuleb(bytes, offset);
  };
  const auto offset_rule = [&bytes](u32 reg, u64 units) {
    bytes.push_back(static_cast<u8>(0x80 | reg));
    putuleb(bytes, units);
  };

  // The common information entry: the frame as every function finds
  // it, before its prologue runs.
  put32(bytes, 0);
  put32(bytes, 0);
  bytes.push_back(1);
  // The "z" augmentation: each record carries a zero-length
  // augmentation-data field, and FDE addresses keep the default
  // absolute eight-byte encoding the relocations below fill.
  bytes.push_back('z');
  bytes.push_back(0);
  putuleb(bytes, 1);
  putsleb(bytes, -8);
  putuleb(bytes, shape.return_register);
  putuleb(bytes, 0);
  def_cfa(shape.stack_pointer, 8);
  if (shape.return_on_stack_at_entry) {
    offset_rule(shape.frame_pointer, 1);
    offset_rule(shape.return_register, 1);
  }
  pad8();
  const u32 cie_length = static_cast<u32>(bytes.size() - 4);
  for (usize at = 0; at < 4; ++at) {
    bytes[at] = static_cast<u8>(cie_length >> (at * 8));
  }

  for (const EhFunction& function : functions) {
    const u64 fde_start = bytes.size();
    put32(bytes, 0);
    // The CIE pointer is the distance back to the CIE from this
    // field's own position.
    put32(bytes, static_cast<u32>(fde_start + 4));
    relocations.push_back(Relocation{
        .section = section_index,
        .offset = fde_start + 8,
        .type = abs_reloc_type,
        .symbol = function.symbol,
        .addend = 0,
    });
    put64(bytes, 0);
    put64(bytes, function.size);
    putuleb(bytes, 0);

    u64 current = 0;
    const auto advance_to = [&](u64 target) {
      const u64 delta = target - current;
      current = target;
      if (delta == 0) {
        return;
      }
      if (delta < 64) {
        bytes.push_back(static_cast<u8>(0x40 + delta));
      } else if (delta <= 0xff) {
        bytes.push_back(0x02);
        bytes.push_back(static_cast<u8>(delta));
      } else if (delta <= 0xffff) {
        bytes.push_back(0x03);
        put16(bytes, static_cast<u16>(delta));
      } else {
        bytes.push_back(0x04);
        put32(bytes, static_cast<u32>(delta));
      }
    };
    // Once the prologue has run the frame pointer stands, and the
    // saved frame pointer and return address sit at fixed offsets
    // from it for the rest of the body. A return restores the
    // entry rule: the stack pointer again, eight bytes up.
    advance_to(function.prologue_end);
    def_cfa(shape.frame_pointer, 16);
    offset_rule(shape.frame_pointer, 2);
    offset_rule(shape.return_register, 1);
    for (const u64 ret : function.ret_offsets) {
      if (ret <= current) {
        continue;
      }
      advance_to(ret);
      def_cfa(shape.stack_pointer, 8);
    }
    pad8();
    const u32 length = static_cast<u32>(bytes.size() - fde_start - 4);
    for (usize at = 0; at < 4; ++at) {
      bytes[fde_start + at] = static_cast<u8>(length >> (at * 8));
    }
  }
  return {std::move(out), std::move(relocations)};
}

}  // namespace codegen::object
