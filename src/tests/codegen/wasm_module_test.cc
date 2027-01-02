// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <algorithm>
#include <array>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "codegen/backend.h"
#include "codegen/direct/wasm32/emit.h"
#include "codegen/direct/wasm32/module.h"
#include "codegen/direct/wasm32/writer.h"
#include "codegen/target.h"
#include "diag/bag.h"
#include "doctest/doctest.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/mem/arena.h"
#include "fpag/str/string_pool_id.h"
#include "i18n/language.h"
#include "ir/common.h"
#include "ir/function.h"
#include "ir/opcode.h"
#include "ir/operand.h"
#include "ir/seq_builder.h"
#include "ir/storage.h"
#include "ir/storage_builder.h"
#include "ir/symbol_table.h"
#include "ir/type.h"
#include "pkg/profile.h"

namespace codegen::direct::wasm32 {

namespace {

u32 read_u32(std::span<const u8>& bytes) {
  u32 value = 0;
  u32 shift = 0;
  while (!bytes.empty()) {
    const u8 byte = bytes[0];
    bytes = bytes.subspan(1);
    value |= static_cast<u32>(byte & 0x7F) << shift;
    if ((byte & 0x80) == 0) {
      break;
    }
    shift += 7;
  }
  return value;
}

std::string_view read_name(std::span<const u8>& bytes) {
  const u32 size = read_u32(bytes);
  const std::string_view name(reinterpret_cast<const char*>(bytes.data()),
                              size);
  bytes = bytes.subspan(size);
  return name;
}

struct Section {
  u8 id = 0;
  std::span<const u8> payload;
};

std::vector<Section> read_sections(const std::vector<u8>& module) {
  std::vector<Section> sections;
  if (module.size() <= 8) {
    return sections;
  }
  std::span<const u8> bytes(module);
  bytes = bytes.subspan(8);  // Magic and version.
  while (!bytes.empty()) {
    const u8 id = bytes[0];
    bytes = bytes.subspan(1);
    const u32 size = read_u32(bytes);
    if (bytes.size() < size) {
      break;
    }
    sections.push_back(Section{id, bytes.first(size)});
    bytes = bytes.subspan(size);
  }
  return sections;
}

// The (module, name) pairs a module's import section declares, in order.
std::vector<std::pair<std::string, std::string>> read_imports(
    const std::vector<u8>& module) {
  std::vector<std::pair<std::string, std::string>> imports;
  for (const Section& section : read_sections(module)) {
    if (section.id != 2) {
      continue;
    }
    std::span<const u8> payload = section.payload;
    const u32 count = read_u32(payload);
    for (u32 i = 0; i < count; ++i) {
      const std::string_view module_name = read_name(payload);
      const std::string_view field = read_name(payload);
      payload = payload.subspan(1);  // the func kind
      read_u32(payload);             // the type the call uses
      imports.emplace_back(module_name, field);
    }
  }
  return imports;
}

// The names a module's export section declares, in order. The core
// format's export section is id 7; 8 starts a function, and 10 and 11
// import and export only in the component encoding above.
std::vector<std::string> read_export_names(const std::vector<u8>& module) {
  std::vector<std::string> names;
  for (const Section& section : read_sections(module)) {
    if (section.id != 7) {
      continue;
    }
    std::span<const u8> payload = section.payload;
    const u32 count = read_u32(payload);
    for (u32 i = 0; i < count; ++i) {
      names.emplace_back(read_name(payload));
      payload = payload.subspan(1);  // the kind
      read_u32(payload);             // the item's index
    }
  }
  return names;
}

// The names a component's import section declares, in order. Every
// import here is an instance import: a plain name followed by the
// instance sort and the type it holds.
std::vector<std::string> read_component_imports(
    const std::vector<u8>& component) {
  std::vector<std::string> names;
  for (const Section& section : read_sections(component)) {
    if (section.id != 10) {
      continue;
    }
    std::span<const u8> payload = section.payload;
    const u32 count = read_u32(payload);
    for (u32 i = 0; i < count; ++i) {
      payload = payload.subspan(1);  // the plain-name attributes byte
      names.emplace_back(read_name(payload));
      payload = payload.subspan(2);  // the instance sort and its type
    }
  }
  return names;
}

// The names a component's export section declares, in order.
std::vector<std::string> read_component_exports(
    const std::vector<u8>& component) {
  std::vector<std::string> names;
  for (const Section& section : read_sections(component)) {
    if (section.id != 11) {
      continue;
    }
    std::span<const u8> payload = section.payload;
    const u32 count = read_u32(payload);
    for (u32 i = 0; i < count; ++i) {
      payload = payload.subspan(1);  // the plain-name attributes byte
      names.emplace_back(read_name(payload));
      payload = payload.subspan(3);  // the instance sort, index, and the
                                     // absent outer type
    }
  }
  return names;
}

// The count of embedded core modules: one section per module, each
// opening with the core module's own preamble.
u32 count_core_modules(const std::vector<u8>& component) {
  u32 count = 0;
  for (const Section& section : read_sections(component)) {
    if (section.id == 1 && section.payload.size() > 4 &&
        section.payload[0] == 0x00 && section.payload[1] == 0x61 &&
        section.payload[2] == 0x73 && section.payload[3] == 0x6D) {
      ++count;
    }
  }
  return count;
}

// The nth core module the component embeds, in section order: the
// dispatch table, the fixup, and the program module.
std::vector<u8> embedded_core_module(const std::vector<u8>& component,
                                     u32 index) {
  u32 seen = 0;
  for (const Section& section : read_sections(component)) {
    if (section.id == 1 && section.payload.size() > 4 &&
        section.payload[0] == 0x00 && section.payload[1] == 0x61 &&
        section.payload[2] == 0x73 && section.payload[3] == 0x6D) {
      if (seen == index) {
        return std::vector<u8>(section.payload.begin(), section.payload.end());
      }
      ++seen;
    }
  }
  return {};
}

FuncBody add_one_body() {
  FuncBody body;
  body.code.byte(0x20);  // local.get
  body.code.u32_leb(0);
  body.code.byte(0x41);  // i32.const
  body.code.i32_leb(1);
  body.code.byte(0x6A);  // i32.add
  return body;
}

// The nth body in the code section. The section lists one body per
// defined function in wasm index order; the three WASI imports take no
// body, so the eight runtime functions come first and a module's own
// functions follow them.
std::span<const u8> code_body_at(const std::vector<u8>& module, u32 index) {
  for (const Section& section : read_sections(module)) {
    if (section.id != 10) {
      continue;
    }
    std::span<const u8> payload = section.payload;
    const u32 count = read_u32(payload);
    for (u32 i = 0; i <= index && i < count; ++i) {
      const u32 size = read_u32(payload);
      if (i == index) {
        return payload.first(size);
      }
      payload = payload.subspan(size);
    }
    return {};
  }
  return {};
}

// The locals a function body declares: the body opens with one group per
// distinct type, each a count and a value type.
u32 local_count_at(const std::vector<u8>& module, u32 index) {
  std::span<const u8> body = code_body_at(module, index);
  if (body.empty()) {
    return 0;
  }
  const u32 groups = read_u32(body);
  u32 total = 0;
  for (u32 group = 0; group < groups; ++group) {
    total += read_u32(body);
    body = body.subspan(1);
  }
  return total;
}

// The eight defined runtime functions occupy the first bodies; a module
// with one own function finds that body here. Pinning the number keeps
// the test honest if the runtime's function count moves.
constexpr u32 FIRST_PROGRAM_BODY = 8;

// One verified free function: `fn not_bool() -> bool { ret !true }`.
// The operand is a literal, so the logical-not sequence is the only one
// the body can hold and the bytes the test looks for cannot belong to
// something else.
ir::VerifiedStorage not_bool_storage(ir::SymbolTable& strings) {
  ir::StorageBuilder builder;
  const ir::TypeIdx i1 = builder.primitive(ir::TypeTag::I1);
  const ir::ImmutableIdx on =
      builder.immutable({.type = i1, .data = {.i1_value = true}});
  const ir::OperandIdx arg =
      builder.operand(ir::Operand::from_immutable(on, i1));
  const ir::RegisterIdx result(0);
  const ir::InstructionIdx not_instr = builder.instr({
      .op = ir::Opcode::Not,
      .flags = {},
      .dst = result,
      .measure = ir::TypeIdx::invalid(),
      .operands = {arg, 1},
  });
  builder.reg({.type = i1, .def_idx = not_instr});
  const ir::OperandIdx ret_arg =
      builder.operand(ir::Operand::from_register(result, i1));
  (void)builder.instr({
      .op = ir::Opcode::Ret,
      .flags = {},
      .dst = ir::RegisterIdx::invalid(),
      .measure = ir::TypeIdx::invalid(),
      .operands = {ret_arg, 1},
  });
  const ir::BlockIdx block = builder.block({
      .instrs = ir::InstructionIdxRange{not_instr, 2},
      .block_params = {},
  });
  builder.function({
      .meta = {.return_type = i1,
               .param_types = {},
               .name = strings.intern("not_bool"),
               .path = str::EMPTY_STRING_ID,
               .kind = ir::SymbolKind::Free,
               .generics = {}},
      .blocks = {block, 1},
  });
  return std::move(builder).build().unwrap();
}

// One verified free function: `fn chain() -> i32` whose single block adds
// one to a running sum `steps` times. Every sum but the last dies at the
// instruction that reads it, so the block holds two values at a time
// however many it names.
ir::VerifiedStorage chain_storage(ir::SymbolTable& strings, u32 steps) {
  ir::StorageBuilder builder;
  const ir::TypeIdx i32_type = builder.primitive(ir::TypeTag::I32);
  const ir::ImmutableIdx one =
      builder.immutable({.type = i32_type, .data = {.i32_value = 1}});
  ir::RegisterIdx sum = ir::RegisterIdx::invalid();
  for (u32 step = 0; step < steps; ++step) {
    const ir::OperandIdx left =
        sum.is_valid()
            ? builder.operand(ir::Operand::from_register(sum, i32_type))
            : builder.operand(ir::Operand::from_immutable(one, i32_type));
    (void)builder.operand(ir::Operand::from_immutable(one, i32_type));
    const ir::InstructionIdx add = builder.instr({
        .op = ir::Opcode::IntAddWrap,
        .flags = {},
        .dst = ir::RegisterIdx(step),
        .measure = ir::TypeIdx::invalid(),
        .operands = {left, 2},
    });
    sum = builder.reg({.type = i32_type, .def_idx = add});
  }
  const ir::OperandIdx ret_arg =
      builder.operand(ir::Operand::from_register(sum, i32_type));
  (void)builder.instr({
      .op = ir::Opcode::Ret,
      .flags = {},
      .dst = ir::RegisterIdx::invalid(),
      .measure = ir::TypeIdx::invalid(),
      .operands = {ret_arg, 1},
  });
  const ir::BlockIdx block = builder.block({
      .instrs = ir::InstructionIdxRange{ir::InstructionIdx(0), steps + 1},
      .block_params = {},
  });
  builder.function({
      .meta = {.return_type = i32_type,
               .param_types = {},
               .name = strings.intern("chain"),
               .path = str::EMPTY_STRING_ID,
               .kind = ir::SymbolKind::Free,
               .generics = {}},
      .blocks = {block, 1},
  });
  return std::move(builder).build().unwrap();
}

// One verified free function: `fn main() -> i32 { ret 1 }`, the entry
// an executable's wasip2 component lifts into `wasi:cli/run`.
ir::VerifiedStorage main_storage(ir::SymbolTable& strings) {
  ir::StorageBuilder builder;
  const ir::TypeIdx i32_type = builder.primitive(ir::TypeTag::I32);
  const ir::ImmutableIdx one =
      builder.immutable({.type = i32_type, .data = {.i32_value = 1}});
  const ir::OperandIdx ret_arg =
      builder.operand(ir::Operand::from_immutable(one, i32_type));
  const ir::InstructionIdx ret_instr = builder.instr({
      .op = ir::Opcode::Ret,
      .flags = {},
      .dst = ir::RegisterIdx::invalid(),
      .measure = ir::TypeIdx::invalid(),
      .operands = {ret_arg, 1},
  });
  builder.reg({.type = i32_type, .def_idx = ret_instr});
  const ir::BlockIdx block = builder.block({
      .instrs = ir::InstructionIdxRange{ret_instr, 1},
      .block_params = {},
  });
  builder.function({
      .meta = {.return_type = i32_type,
               .param_types = {},
               .name = strings.intern("main"),
               .path = str::EMPTY_STRING_ID,
               .kind = ir::SymbolKind::Free,
               .generics = {}},
      .blocks = {block, 1},
  });
  return std::move(builder).build().unwrap();
}

// A module whose `main` calls one extern "C" declaration with four
// word-sized parameters and a single-word result, the shape libc-style
// imports take. `name` is the symbol the call imports.
// `mismatched_signature` widens the result to 64 bits, so the
// declaration's shape is not the runtime slot's.
ir::VerifiedStorage extern_storage(ir::SymbolTable& strings,
                                   std::string_view name,
                                   bool aggregate_result,
                                   bool mismatched_signature = false) {
  ir::StorageBuilder builder;
  const ir::TypeIdx i32 = builder.primitive(ir::TypeTag::I32);
  const ir::TypeIdx ret =
      aggregate_result
          ? builder.array_type(i32, 1)
          : builder.primitive(mismatched_signature ? ir::TypeTag::U64
                                                   : ir::TypeTag::U16);

  // The parameter range must name consecutive type indices, so the four
  // pointer types are created in one run, after their pointees.
  const ir::TypeIdx pointee_i8 = builder.primitive(ir::TypeTag::I8);
  const ir::TypeIdx pointee_u8 = builder.primitive(ir::TypeTag::U8);
  const ir::TypeIdx pointee_u16 = builder.primitive(ir::TypeTag::U16);
  const ir::TypeIdx pointee_i64 = builder.primitive(ir::TypeTag::I64);
  ir::TypeSeq params;
  params.push(builder.raw_pointer_type(pointee_i8, true));
  params.push(builder.raw_pointer_type(pointee_u8, true));
  params.push(builder.raw_pointer_type(pointee_u16, true));
  params.push(builder.raw_pointer_type(pointee_i64, true));
  const ir::ExternalFunctionIdx callee =
      builder.external_function({.meta = {.return_type = ret,
                                          .param_types = params.finish(),
                                          .name = strings.intern(name),
                                          .path = str::EMPTY_STRING_ID,
                                          .kind = ir::SymbolKind::Foreign,
                                          .generics = {}},
                                 .calling_conv = ir::CallingConvention::C});

  const ir::TypeIdx rptr = builder.raw_pointer_type(i32, true);

  const ir::OperandIdx callee_op =
      builder.operand(ir::Operand::from_external_function(
          callee, builder.primitive(ir::TypeTag::Function)));
  const ir::ImmutableIdx zero =
      builder.immutable({.type = i32, .data = {.i32_value = 0}});
  const ir::ImmutableIdx one =
      builder.immutable({.type = i32, .data = {.i32_value = 1}});
  const ir::ImmutableIdx null =
      builder.immutable({.type = rptr, .data = {.mutptr = 0}});
  (void)builder.operand(ir::Operand::from_immutable(one, i32));
  (void)builder.operand(ir::Operand::from_immutable(null, rptr));
  (void)builder.operand(ir::Operand::from_immutable(one, i32));
  (void)builder.operand(ir::Operand::from_immutable(null, rptr));

  const ir::RegisterIdx call_result(0);
  const ir::InstructionIdx call = builder.instr({
      .op = ir::Opcode::Call,
      .flags = {},
      .dst = call_result,
      .measure = ir::TypeIdx::invalid(),
      .operands = {callee_op, 5},
  });
  builder.reg({.type = ret, .def_idx = call});
  const ir::OperandIdx ret_arg =
      builder.operand(ir::Operand::from_immutable(zero, i32));
  (void)builder.instr({
      .op = ir::Opcode::Ret,
      .flags = {},
      .dst = ir::RegisterIdx::invalid(),
      .measure = ir::TypeIdx::invalid(),
      .operands = {ret_arg, 1},
  });
  const ir::BlockIdx block = builder.block({
      .instrs = ir::InstructionIdxRange{call, 2},
      .block_params = {},
  });
  builder.function({
      .meta = {.return_type = i32,
               .param_types = {},
               .name = strings.intern("main"),
               .path = str::EMPTY_STRING_ID,
               .kind = ir::SymbolKind::Free,
               .generics = {}},
      .blocks = {block, 1},
  });
  return std::move(builder).build().unwrap();
}

// Runs the whole backend on a wasm target, so a case checks the module
// the compiler would write rather than one the test assembles.
base::Result<std::vector<u8>, codegen::EmitError> emit_test_module(
    ir::VerifiedStorage storage,
    ir::SymbolTable& strings,
    std::string_view triple = "wasm32-unknown-emscripten",
    bool emit_entry = false,
    pkg::DebugInfoLevel debug_info = pkg::DebugInfoLevel::Off) {
  mem::Arena arena;
  arena.reserve(1u << 20);
  diag::DiagBag bag{arena, i18n::Language::EnUs};
  codegen::EmitRequest request{
      .storage = std::move(storage),
      .instr_spans = {},
      .instr_site_names = {},
      .strings = &strings,
      .bag = &bag,
      .target = codegen::Target{std::string(triple), ir::PointerWidth::W32},
      .emit_entry = emit_entry,
      .exported_functions = {},
      .module_name = {},
      .kind = codegen::OutputKind::Module,
      .options = codegen::EmitOptions{.debug_info = debug_info,
                                      .optimizations = {},
                                      .split_dwarf = false,
                                      .dwo_name = {}},
      .debug_files = {},
      .instr_locations = {},
      .func_locations = {},
      .debug_variables = {},
      .debug_scopes = {},
      .instr_scopes = {},
      .struct_field_names = {},
  };
  return emit_module(std::move(request));
}

bool any_body_contains(const std::vector<u8>& module,
                       std::span<const u8> needle);

TEST_CASE("A wasip1 module imports a runtime-known extern by its own name") {
  ir::SymbolTable strings;
  const std::vector<u8> module =
      emit_test_module(extern_storage(strings, "fd_write", false), strings,
                       "wasm32-wasip1")
          .unwrap();
  // The runtime and the extern name the same preview1 import; the module
  // carries it once, in the slot the runtime reserves for it.
  const std::vector<std::pair<std::string, std::string>> imports =
      read_imports(module);
  CHECK(imports.size() == 3);
  CHECK(imports[0] == std::pair(std::string("wasi_snapshot_preview1"),
                                std::string("fd_write")));
  CHECK(imports[1] == std::pair(std::string("wasi_snapshot_preview1"),
                                std::string("fd_read")));
  CHECK(imports[2] == std::pair(std::string("wasi_snapshot_preview1"),
                                std::string("proc_exit")));
}

TEST_CASE("A wasip1 module imports an unknown extern from preview1") {
  ir::SymbolTable strings;
  const std::vector<u8> module =
      emit_test_module(extern_storage(strings, "my_host_call", false), strings,
                       "wasm32-wasip1")
          .unwrap();
  const std::vector<std::pair<std::string, std::string>> imports =
      read_imports(module);
  CHECK(imports.size() == 4);
  CHECK(imports[3] == std::pair(std::string("wasi_snapshot_preview1"),
                                std::string("my_host_call")));
  // The call names the new import: the runtime's three WASI imports
  // occupy indices 0-2, so my_host_call is the next index.
  const std::array<u8, 2> call_import{0x10, 0x03};
  CHECK(any_body_contains(module, call_import));
}

TEST_CASE("A wasip1 module declines an extern a preview1 import cannot carry") {
  ir::SymbolTable strings;
  // An aggregate result rides as an address word on the Alcy side, but
  // preview1 imports carry scalars only, so the module is refused rather
  // than written with a mismatched signature.
  const auto emitted = emit_test_module(
      extern_storage(strings, "my_host_call", true), strings, "wasm32-wasip1");
  CHECK(emitted.is_err());
}

TEST_CASE(
    "A wasip1 module refuses the runtime's fd_write with another signature") {
  ir::SymbolTable strings;
  // The runtime answers `fd_write` itself; an extern that names it with
  // a different signature must not bind to the runtime's import.
  const auto emitted = emit_test_module(
      extern_storage(strings, "fd_write", false, /*mismatched_signature=*/true),
      strings, "wasm32-wasip1");
  CHECK(emitted.is_err());
}

TEST_CASE(
    "A wasip2 module refuses the runtime's alcy_alloc with another signature") {
  ir::SymbolTable strings;
  // Same rule for the runtime's own slots on wasip2: a signature that
  // is not the slot's is refused, not bound.
  const auto emitted =
      emit_test_module(extern_storage(strings, "alcy_alloc", false,
                                      /*mismatched_signature=*/true),
                       strings, "wasm32-wasip2");
  CHECK(emitted.is_err());
}

TEST_CASE("A wasip2 module still refuses unknown externs") {
  ir::SymbolTable strings;
  const auto emitted = emit_test_module(
      extern_storage(strings, "my_host_call", false), strings, "wasm32-wasip2");
  CHECK(emitted.is_err());
}

// Whether any function body in the code section holds `needle`.
bool any_body_contains(const std::vector<u8>& module,
                       std::span<const u8> needle) {
  for (const Section& section : read_sections(module)) {
    if (section.id != 10) {
      continue;
    }
    std::span<const u8> payload = section.payload;
    const u32 count = read_u32(payload);
    for (u32 i = 0; i < count; ++i) {
      const u32 size = read_u32(payload);
      const std::span<const u8> body = payload.first(size);
      if (std::search(body.begin(), body.end(), needle.begin(), needle.end()) !=
          body.end()) {
        return true;
      }
      payload = payload.subspan(size);
    }
  }
  return false;
}

}  // namespace

TEST_CASE("A wasip2 module imports the component-model surface") {
  ir::SymbolTable strings;
  const std::vector<u8> component =
      emit_test_module(main_storage(strings), strings, "wasm32-wasip2", true)
          .unwrap();
  const std::vector<u8> module = embedded_core_module(component, 2);
  CHECK(!module.empty());

  // The runtime's imports, in the order the emitter declares them: the
  // wasi interfaces version-pinned, and the dispatch table the
  // component re-points after instantiation.
  const std::vector<std::pair<std::string, std::string>> imports =
      read_imports(module);
  // The runtime's imports, in the order the emitter declares them:
  // the wasi interfaces version-pinned, the streams' dispatchers, and
  // the filesystem surface's seventeen slots beside them.
  CHECK(imports.size() == 24);
  CHECK(imports[0] ==
        std::pair("wasi:io/error@0.2.12", "[resource-drop]error"));
  CHECK(imports[1] == std::pair("wasi:cli/stdout@0.2.12", "get-stdout"));
  CHECK(imports[2] == std::pair("wasi:cli/stderr@0.2.12", "get-stderr"));
  CHECK(imports[3] == std::pair("wasi:cli/stdin@0.2.12", "get-stdin"));
  CHECK(imports[4] == std::pair("wasi:cli/exit@0.2.12", "exit-with-code"));
  CHECK(imports[5] == std::pair("wasi:cli/shim", "write"));
  CHECK(imports[6] == std::pair("wasi:cli/shim", "read"));
  CHECK(imports[7] == std::pair("wasi:cli/shim", "preopens"));
  CHECK(imports[8] == std::pair("wasi:cli/shim", "open-at"));
  CHECK(imports[9] == std::pair("wasi:cli/shim", "rvs"));
  CHECK(imports[10] == std::pair("wasi:cli/shim", "wvs"));
  CHECK(imports[11] == std::pair("wasi:cli/shim", "bwrite"));
  CHECK(imports[12] == std::pair("wasi:cli/shim", "bread"));
  CHECK(imports[13] == std::pair("wasi:cli/shim", "sync"));
  CHECK(imports[14] == std::pair("wasi:cli/shim", "sync-data"));
  CHECK(imports[15] == std::pair("wasi:cli/shim", "dropd"));
  CHECK(imports[16] == std::pair("wasi:cli/shim", "drops"));
  CHECK(imports[17] == std::pair("wasi:cli/shim", "dropo"));
  CHECK(imports[18] == std::pair("wasi:cli/shim", "mkdir-at"));
  CHECK(imports[19] == std::pair("wasi:cli/shim", "set-size"));
  CHECK(imports[20] == std::pair("wasi:cli/shim", "stat-at"));
  CHECK(imports[21] == std::pair("wasi:cli/shim", "rename-at"));
  CHECK(imports[22] == std::pair("wasi:cli/shim", "unlink-at"));
  CHECK(imports[23] == std::pair("wasi:cli/shim", "rmdir-at"));

  // The host reaches the memory, the canonical allocator, and the entry
  // it starts.
  const std::vector<std::string> exports = read_export_names(module);
  CHECK(exports.size() == 3);
  CHECK(exports[0] == "memory");
  CHECK(exports[1] == "cabi_realloc");
  CHECK(exports[2] == "_start");

  // The three stream handles the entry gathers before the program runs.
  for (const Section& section : read_sections(module)) {
    if (section.id == 6) {
      std::span<const u8> payload = section.payload;
      CHECK(read_u32(payload) == 6);
    }
  }
}

TEST_CASE("A wasip2 module wraps in the component the host starts") {
  ir::SymbolTable strings;
  const std::vector<u8> component =
      emit_test_module(main_storage(strings), strings, "wasm32-wasip2", true)
          .unwrap();

  // The preamble names the component layer, not a core module's.
  CHECK(component[0] == 0x00);
  CHECK(component[1] == 0x61);
  CHECK(component[2] == 0x73);
  CHECK(component[3] == 0x6D);
  CHECK(component[4] == 0x0D);
  CHECK(component[5] == 0x00);
  CHECK(component[6] == 0x01);
  CHECK(component[7] == 0x00);

  // The wasi interfaces the runtime meets, version included.
  const std::vector<std::string> imports = read_component_imports(component);
  const std::string_view interfaces[] = {
      "wasi:io/error@0.2.12",         "wasi:io/streams@0.2.12",
      "wasi:cli/stdin@0.2.12",        "wasi:cli/stdout@0.2.12",
      "wasi:cli/stderr@0.2.12",       "wasi:cli/exit@0.2.12",
      "wasi:filesystem/types@0.2.12", "wasi:filesystem/preopens@0.2.12",
  };
  CHECK(imports.size() == std::size(interfaces));
  for (usize i = 0; i < std::size(interfaces); ++i) {
    CHECK(imports[i] == interfaces[i]);
  }

  // The component embeds the dispatch table, the fixup, and the module.
  CHECK(count_core_modules(component) == 3);

  // The host starts the component through the interface export.
  const std::vector<std::string> exports = read_component_exports(component);
  CHECK(exports.size() == 1);
  CHECK(exports[0] == "wasi:cli/run@0.2.12");

  // The same request wraps into the same bytes: a build is reproducible.
  ir::SymbolTable again;
  const std::vector<u8> second =
      emit_test_module(main_storage(again), again, "wasm32-wasip2", true)
          .unwrap();
  CHECK(second == component);
}

TEST_CASE("A module lays its sections in the format's order") {
  ModuleBuilder builder;
  const u32 type = builder.add_type(FuncType{{ValType::I32}, {ValType::I32}});
  const u32 proc_exit =
      builder.add_import("wasi_snapshot_preview1", "proc_exit",
                         builder.add_type(FuncType{{ValType::I32}, {}}));
  CHECK(proc_exit == 0);
  builder.set_memory(1);
  const u32 function = builder.add_function(type);
  builder.set_body(function, add_one_body());
  builder.export_function("f", function);
  builder.export_memory("memory");
  builder.add_global(ValType::I32, true, 0x1000);
  builder.add_data(std::array<u8, 2>{0x68, 0x69});
  builder.set_start(function);

  const std::vector<u8> module = builder.finish();
  CHECK(module.size() > 8);
  CHECK(module[0] == 0x00);
  CHECK(module[1] == 0x61);
  CHECK(module[2] == 0x73);
  CHECK(module[3] == 0x6D);
  CHECK(module[4] == 0x01);

  std::vector<Section> sections = read_sections(module);
  // Type, import, function, memory, global, export, start, code, data.
  CHECK(sections.size() == 9);
  if (sections.size() != 9) {
    return;
  }
  CHECK(sections[0].id == 1);
  CHECK(sections[1].id == 2);
  CHECK(sections[2].id == 3);
  CHECK(sections[3].id == 5);
  CHECK(sections[4].id == 6);
  CHECK(sections[5].id == 7);
  CHECK(sections[6].id == 8);
  CHECK(sections[7].id == 10);
  CHECK(sections[8].id == 11);

  {
    // Two types: (i32)->i32 and (i32)->().
    std::span<const u8> payload = sections[0].payload;
    CHECK(read_u32(payload) == 2);
    CHECK(payload[0] == 0x60);
    payload = payload.subspan(1);
    CHECK(read_u32(payload) == 1);
    CHECK(payload[0] == static_cast<u8>(ValType::I32));
    payload = payload.subspan(1);
    CHECK(read_u32(payload) == 1);
    CHECK(payload[0] == static_cast<u8>(ValType::I32));
  }
  {
    std::span<const u8> payload = sections[1].payload;
    CHECK(read_u32(payload) == 1);
    CHECK(read_name(payload) == "wasi_snapshot_preview1");
    CHECK(read_name(payload) == "proc_exit");
    CHECK(payload[0] == 0x00);
    payload = payload.subspan(1);
    CHECK(read_u32(payload) == 1);
  }
  {
    std::span<const u8> payload = sections[2].payload;
    CHECK(read_u32(payload) == 1);
    CHECK(read_u32(payload) == 0);
  }
  {
    std::span<const u8> payload = sections[3].payload;
    CHECK(read_u32(payload) == 1);  // One memory.
    CHECK(payload[0] == 0x00);      // No maximum.
    payload = payload.subspan(1);
    CHECK(read_u32(payload) == 1);  // One page.
  }
  {
    std::span<const u8> payload = sections[4].payload;
    CHECK(read_u32(payload) == 1);
    CHECK(payload[0] == static_cast<u8>(ValType::I32));
    CHECK(payload[1] == 0x01);
    CHECK(payload[2] == 0x41);
  }
  {
    std::span<const u8> payload = sections[5].payload;
    CHECK(read_u32(payload) == 2);
    CHECK(read_name(payload) == "f");
    CHECK(payload[0] == 0x00);
    payload = payload.subspan(1);
    CHECK(read_u32(payload) == 1);
    CHECK(read_name(payload) == "memory");
    CHECK(payload[0] == 0x02);
  }
  CHECK(read_u32(sections[6].payload) == 1);
  {
    std::span<const u8> payload = sections[7].payload;
    CHECK(read_u32(payload) == 1);
    const u32 size = read_u32(payload);
    CHECK(payload.size() == size);
    CHECK(read_u32(payload) == 0);  // No locals; the parameter is local 0.
    CHECK(payload[0] == 0x20);      // local.get 0
    CHECK(payload.size() == 6);
    CHECK(payload[5] == 0x0B);  // The builder's closing end.
  }
  {
    std::span<const u8> payload = sections[8].payload;
    CHECK(read_u32(payload) == 1);
    CHECK(payload[0] == 0x00);
    CHECK(payload[1] == 0x41);
    CHECK(payload[2] == 0x00);  // Offset zero.
    CHECK(payload[3] == 0x0B);
    CHECK(read_u32(payload = payload.subspan(4)) == 2);
    CHECK(payload[0] == 'h');
    CHECK(payload[1] == 'i');
  }
}

TEST_CASE("Imports take the first function indices") {
  ModuleBuilder builder;
  const u32 exits = builder.add_type(FuncType{{ValType::I32}, {}});
  const u32 import =
      builder.add_import("wasi_snapshot_preview1", "proc_exit", exits);
  const u32 defined = builder.add_function(exits);
  CHECK(import == 0);
  CHECK(defined == 1);
  FuncBody body;
  builder.set_body(defined, std::move(body));
  builder.set_start(defined);

  const std::vector<u8> module = builder.finish();
  std::vector<Section> sections = read_sections(module);
  CHECK(sections.size() == 5);  // Type, import, function, start, code.
  if (sections.size() != 5) {
    return;
  }
  CHECK(sections[3].id == 8);
  CHECK(read_u32(sections[3].payload) == 1);
}

TEST_CASE("A table holds the functions its elements name") {
  ModuleBuilder builder;
  const u32 type = builder.add_type(FuncType{{}, {ValType::I32}});
  const u32 function = builder.add_function(type);
  builder.set_body(function, FuncBody{});
  builder.set_table(3);
  const u32 entries[1] = {function};
  builder.add_element(2, entries);

  const std::vector<u8> module = builder.finish();
  std::vector<Section> sections = read_sections(module);
  // Type, function, table, element, code.
  CHECK(sections.size() == 5);
  if (sections.size() != 5) {
    return;
  }
  CHECK(sections[0].id == 1);
  CHECK(sections[1].id == 3);
  CHECK(sections[2].id == 4);
  CHECK(sections[3].id == 9);
  CHECK(sections[4].id == 10);

  std::span<const u8> table = sections[2].payload;
  CHECK(read_u32(table) == 1);  // One table.
  CHECK(table[0] == 0x70);      // funcref.
  CHECK(table[1] == 0x00);      // No maximum.
  std::span<const u8> limits = table.subspan(2);
  CHECK(read_u32(limits) == 3);

  std::span<const u8> element = sections[3].payload;
  CHECK(read_u32(element) == 1);  // One segment.
  CHECK(element[0] == 0x00);      // Active, table 0.
  CHECK(element[1] == 0x41);      // i32.const
  std::span<const u8> offset = element.subspan(2);
  CHECK(read_u32(offset) == 2);
}

TEST_CASE("Data segments are aligned and keep their offsets") {
  ModuleBuilder builder;
  builder.set_memory(1);
  const u32 first =
      builder.add_data(std::array<u8, 5>{0x01, 0x02, 0x03, 0x04, 0x05});
  const u32 second = builder.add_data(std::array<u8, 1>{0x06}, 4);
  CHECK(first == 0);
  CHECK(second == 8);

  const std::vector<u8> module = builder.finish();
  std::vector<Section> sections = read_sections(module);
  CHECK(sections.size() == 2);  // Memory and data.
  if (sections.size() != 2) {
    return;
  }
  std::span<const u8> payload = sections[1].payload;
  CHECK(read_u32(payload) == 2);
  payload = payload.subspan(4);  // Active segment, i32.const 0, end.
  CHECK(read_u32(payload) == 5);
}

TEST_CASE("A bool complement is the logical not") {
  // A canonical bool is one 0/1 word. Emitting `~x` as an all-ones
  // complement left `!true` as 0xFFFFFFFF, which every branch still read
  // as true; the emitter has to write the logical not instead.
  ir::SymbolTable strings{16};
  base::Result<std::vector<u8>, codegen::EmitError> emitted =
      emit_test_module(not_bool_storage(strings), strings);
  CHECK(emitted.is_ok());
  if (emitted.is_err()) {
    return;
  }
  const std::vector<u8> module = std::move(emitted).unwrap();
  const std::span<const u8> body = code_body_at(module, FIRST_PROGRAM_BODY);
  CHECK(!body.empty());
  // `i32.const 1; i32.eqz`: the true operand and the logical not.
  const std::array<u8, 3> logical_not{0x41, 0x01, 0x45};
  CHECK(std::search(body.begin(), body.end(), logical_not.begin(),
                    logical_not.end()) != body.end());
  // `i32.const -1; i32.xor`: the complement this case exists to reject.
  const std::array<u8, 3> complement{0x41, 0x7F, 0x73};
  CHECK(std::search(body.begin(), body.end(), complement.begin(),
                    complement.end()) == body.end());
}

TEST_CASE("A block's locals count the values it holds at once") {
  // A local per register held a function at the engine's 50000 locals
  // whatever the source spelled, and release inlining alone reached it.
  // The local a value lives in is free once the last instruction that
  // reads it has run.
  ir::SymbolTable strings{16};
  constexpr u32 STEPS = 60000;
  base::Result<std::vector<u8>, codegen::EmitError> emitted =
      emit_test_module(chain_storage(strings, STEPS), strings);
  CHECK(emitted.is_ok());
  if (emitted.is_err()) {
    return;
  }
  const std::vector<u8> module = std::move(emitted).unwrap();
  CHECK(local_count_at(module, FIRST_PROGRAM_BODY) < 16);
}

TEST_CASE("A failed wasm allocation panics instead of trapping") {
  // The bump allocator grows the memory and used to drop the result: a
  // failed grow still returned the block, and the caller's first write
  // trapped somewhere else. The result is checked and reported now.
  ir::SymbolTable strings{16};
  base::Result<std::vector<u8>, codegen::EmitError> emitted =
      emit_test_module(not_bool_storage(strings), strings);
  CHECK(emitted.is_ok());
  if (emitted.is_err()) {
    return;
  }
  const std::vector<u8> module = std::move(emitted).unwrap();
  // `memory.grow 0; i32.const -1; i32.eq`: grow reports failure as -1.
  const std::array<u8, 5> grow_check{0x40, 0x00, 0x41, 0x7F, 0x46};
  CHECK(any_body_contains(module, grow_check));
  // `call 4` is the runtime's panic (p1 slots 0-2 are the WASI
  // imports) and `unreachable` ends the branch.
  const std::array<u8, 3> panic_call{0x10, 0x04, 0x00};
  CHECK(any_body_contains(module, panic_call));
  // And the message the panic writes is part of the module's data.
  constexpr std::string_view MESSAGE = "allocation failed";
  const std::span<const u8> message(reinterpret_cast<const u8*>(MESSAGE.data()),
                                    MESSAGE.size());
  CHECK(std::search(module.begin(), module.end(), message.begin(),
                    message.end()) != module.end());
}

TEST_CASE("A debug build's module names its functions") {
  ir::SymbolTable strings{16};
  const std::vector<u8> module =
      emit_test_module(not_bool_storage(strings), strings, "wasm32-wasip1",
                       false, pkg::DebugInfoLevel::Line)
          .unwrap();
  std::span<const u8> names;
  for (const Section& section : read_sections(module)) {
    if (section.id != 0) {
      continue;
    }
    std::span<const u8> payload = section.payload;
    if (read_name(payload) == "name") {
      names = payload;
    }
  }
  CHECK(!names.empty());
  if (names.empty()) {
    return;
  }
  // The function-names subsection: id 0, its size, the count, then one
  // (index, name) pair per defined function. The emitter's own runtime
  // bodies share the index space, so the case checks the program's
  // function by name rather than by position.
  CHECK(names[0] == 0);
  names = names.subspan(1);
  const u32 subsection_size = read_u32(names);
  CHECK(subsection_size == names.size());
  const u32 count = read_u32(names);
  CHECK(count > 0);
  bool saw_not_bool = false;
  for (u32 entry = 0; entry < count; ++entry) {
    (void)read_u32(names);
    if (read_name(names) == "not_bool") {
      saw_not_bool = true;
    }
  }
  CHECK(saw_not_bool);
}

TEST_CASE("A module without debug information carries no name section") {
  ir::SymbolTable strings{16};
  const std::vector<u8> module =
      emit_test_module(not_bool_storage(strings), strings).unwrap();
  for (const Section& section : read_sections(module)) {
    CHECK(section.id != 0);
  }
}

}  // namespace codegen::direct::wasm32
