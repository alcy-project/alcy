// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "ir/deserialize.h"

#include <array>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/hash.h"
#include "doctest/doctest.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "ir/binary_format.h"
#include "ir/common.h"
#include "ir/function.h"
#include "ir/inline_asm.h"
#include "ir/opcode.h"
#include "ir/parametric.h"
#include "ir/seq_builder.h"
#include "ir/serialize.h"
#include "ir/storage.h"
#include "ir/storage_builder.h"
#include "ir/summary.h"
#include "ir/symbol_table.h"
#include "ir/type.h"
#include "ir/write_input.h"
#include "tests/ir/ir_fixtures.h"

namespace ir {

namespace {

// A write input aliasing a loaded package's own buffers, so a test can
// serialize what it just read back.
struct LoadedInput {
  std::vector<std::string_view> files;
  std::vector<AddrName> addr_names;
  std::span<const SummaryEntry> summary;
  WriteInput input;

  explicit LoadedInput(LoadedIr& loaded) {
    files.reserve(loaded.file_names.size());
    for (const std::string& name : loaded.file_names) {
      files.push_back(name);
    }
    addr_names.reserve(loaded.addr_names.size());
    for (const LoadedIr::AddrNameEntry& entry : loaded.addr_names) {
      addr_names.push_back(
          AddrName{entry.reg, entry.name, entry.is_param, entry.is_capture});
    }
    summary = loaded.summary;
    input = WriteInput{
        .storage = &*loaded.storage,
        .strings = loaded.strings.get(),
        .instr_spans = loaded.instr_spans,
        .files = FileTable{.names = files, .hashes = loaded.file_hashes},
        .addr_names = addr_names,
        .summary = summary,
        .needs_drop = loaded.needs_drop,
        .not_movable = loaded.not_movable,
        .prelude_functions = loaded.prelude_functions,
        .width = loaded.width,
        .compiler_version = loaded.compiler_version,
    };
  }
};

// Restores the trailing checksum after a case patches the body, so the
// structural error under test is the one reported rather than the
// checksum mismatch the same patch also caused.
void reseal(std::vector<u8>& bytes) {
  const base::Digest128 hash =
      base::hash128(std::span<const u8>(bytes.data(), bytes.size() - 16));
  const std::array<u8, 16> raw = hash.bytes();
  for (u32 i = 0; i < 16; ++i) {
    bytes[bytes.size() - 16 + i] = raw[i];
  }
}

}  // namespace

TEST_CASE("A serialized package reads back as the same bytes") {
  ir::SymbolTable strings;
  const Storage storage = test::composite_storage(strings);
  const std::vector<u8> bytes = test::composite_bytes(strings, storage);

  base::Result<LoadedIr, IrLoadError> loaded = deserialize(bytes);
  CHECK(loaded.is_ok());
  if (loaded.is_err()) {
    return;
  }
  LoadedIr package = std::move(loaded).unwrap();

  // The side tables came back.
  CHECK(package.width == PointerWidth::W64);
  CHECK(package.compiler_version == "0.0.0-test");
  CHECK(package.prelude_functions == 0);
  CHECK(package.file_names.size() == 1);
  CHECK(package.file_names[0] == "main.al");
  CHECK(package.instr_spans.size() == 4);
  CHECK(package.instr_spans[2].offset == 5);
  CHECK(package.instr_spans[2].length == 6);
  CHECK(package.addr_names.size() == 1);
  CHECK(package.addr_names[0].name == "x");
  CHECK(package.addr_names[0].reg.idx == 0);

  // The storage resolves through the interner the reader built.
  const Storage& read = *package.storage;
  CHECK(read.functions().size() == 1);
  CHECK(read.instrs().size() == 4);
  CHECK(package.strings->get(read.functions()[FunctionIdx(0)].meta.name) ==
        "main");

  // The trait tables ride the section the writer omits while empty:
  // one byte per type, the rows the fixture set exactly as it set them.
  CHECK(package.needs_drop == test::trait_bytes(read, true));
  CHECK(package.not_movable == test::trait_bytes(read, false));

  // Reading and writing again produces the bytes it read.
  LoadedInput input(package);
  CHECK(serialize(input.input) == bytes);
}

TEST_CASE("A pooled string immutable survives the binary form") {
  SymbolTable strings;
  const std::string_view text("ab\0cd", 5);
  const std::optional<str::StringPoolId> maybe_id = strings.intern_copied(text);
  CHECK(maybe_id.has_value());
  if (!maybe_id.has_value()) {
    return;
  }
  const str::StringPoolId id = *maybe_id;
  StorageBuilder builder;
  const TypeIdx str = builder.primitive(TypeTag::Str);
  const ImmutableIdx imm =
      builder.immutable({.type = str, .data = {.str_id_value = id}});
  const OperandIdx operand = builder.operand(Operand::from_immutable(imm, str));
  const BlockIdx entry = builder.block({{}, {}});
  const InstructionIdx ret = builder.instr({.op = Opcode::Ret,
                                            .flags = {},
                                            .dst = RegisterIdx::invalid(),
                                            .measure = TypeIdx::invalid(),
                                            .operands = {operand, 1}});
  builder.set_block_instrs(entry, {ret, 1});
  const std::optional<str::StringPoolId> maybe_main =
      strings.intern_copied("main");
  CHECK(maybe_main.has_value());
  if (!maybe_main.has_value()) {
    return;
  }
  builder.function({.meta = {.return_type = str,
                             .param_types = {},
                             .name = *maybe_main,
                             .path = str::EMPTY_STRING_ID,
                             .kind = SymbolKind::Free,
                             .generics = TypeIdxRange{}},
                    .blocks = {entry, 1}});
  const Storage storage = std::move(builder).build().unwrap().unwrap();

  const std::array<std::string_view, 1> names{"main.al"};
  const std::array<AddrName, 0> addr_names{};
  const WriteInput input{
      .storage = &storage,
      .strings = &strings,
      .instr_spans = {},
      .files = FileTable{.names = names, .hashes = {}},
      .addr_names = addr_names,
      .summary = {},
      .prelude_functions = 0,
      .width = PointerWidth::W64,
      .compiler_version = "0.0.0-test",
  };
  const std::vector<u8> bytes = serialize(input);
  base::Result<LoadedIr, IrLoadError> loaded = deserialize(bytes);
  CHECK(loaded.is_ok());
  if (loaded.is_err()) {
    return;
  }
  LoadedIr package = std::move(loaded).unwrap();
  const Storage& read = *package.storage;
  const Immutable& back = read.immutables()[ImmutableIdx(0)];
  CHECK(package.strings->get(back.data.str_id_value) == text);
  LoadedInput again(package);
  CHECK(serialize(again.input) == bytes);
}

TEST_CASE("A const argument survives the binary form") {
  StorageBuilder builder;
  ir::SymbolTable strings{16};
  const TypeIdx i32 = builder.primitive(TypeTag::I32);
  const TypeIdx four = builder.const_type(4);
  const TypeIdx eight = builder.const_type(8);

  TypeSeq params;
  params.push(builder.ref_type(i32));
  params.push(builder.ref_type(four));
  params.push(builder.ref_type(eight));
  (void)builder.struct_type(strings.intern("ArrayVec"), TypeIdxRange{},
                            params.finish());

  const Storage storage = std::move(builder).build().unwrap().unwrap();
  const WriteInput input{
      .storage = &storage,
      .strings = &strings,
      .instr_spans = {},
      .files = {},
      .addr_names = {},
      .summary = {},
      .prelude_functions = 0,
      .width = PointerWidth::W64,
      .compiler_version = "0.0.0-test",
  };
  const std::vector<u8> bytes = serialize(input);

  base::Result<LoadedIr, IrLoadError> loaded = deserialize(bytes);
  CHECK(loaded.is_ok());
  if (loaded.is_err()) {
    return;
  }
  LoadedIr package = std::move(loaded).unwrap();
  const Storage& read = *package.storage;
  // Both values came back, and stayed apart: one row per distinct
  // argument, in the order they were interned.
  CHECK(read.const_types().size() == 2);
  if (read.const_types().size() == 2) {
    CHECK(read.const_types()[ConstTypeIdx(0)].value == 4);
    CHECK(read.const_types()[ConstTypeIdx(1)].value == 8);
  }

  LoadedInput reinput(package);
  CHECK(serialize(reinput.input) == bytes);
}

TEST_CASE("An inline asm survives the binary form") {
  // A module with one InlineAsm instruction: the descriptor operand,
  // one input value, and the side tables the descriptor points at all
  // have to make it through the reader.
  StorageBuilder builder;
  ir::SymbolTable strings;
  const TypeIdx i32 = builder.primitive(TypeTag::I32);
  const TypeIdx void_ty = builder.primitive(TypeTag::Void);

  const str::StringPoolId templ = strings.intern("syscall");
  const str::StringPoolId rax = strings.intern("rax");
  const str::StringPoolId rcx = strings.intern("rcx");
  const InlineAsmOperandIdxRange operands_range{InlineAsmOperandIdx(0), 1};
  const InlineAsmClobberIdxRange clobbers_range{InlineAsmClobberIdx(0), 1};
  builder.inline_asm_operand({.kind = InlineAsmOperandKind::In, .reg = rax});
  builder.inline_asm_clobber({.name = rcx});
  const InlineAsmIdx asm_idx = builder.inline_asm(
      {.templ = templ, .operands = operands_range, .clobbers = clobbers_range});

  const ImmutableIdx one =
      builder.immutable({.type = i32, .data = {.i32_value = 1}});
  const OperandIdx descriptor =
      builder.operand(Operand::from_inline_asm(asm_idx, void_ty));
  (void)builder.operand(Operand::from_immutable(one, i32));
  const InstructionIdx asm_instr = builder.instr({
      .op = Opcode::InlineAsm,
      .flags = {},
      .dst = RegisterIdx::invalid(),
      .measure = TypeIdx::invalid(),
      .operands = {descriptor, 2},
  });
  const OperandIdx ret_value =
      builder.operand(Operand::from_immutable(one, i32));
  (void)builder.instr({
      .op = Opcode::Ret,
      .flags = {},
      .dst = RegisterIdx::invalid(),
      .measure = TypeIdx::invalid(),
      .operands = {ret_value, 1},
  });
  const BlockIdx block = builder.block({
      .instrs = ir::InstructionIdxRange{asm_instr, 2},
      .block_params = {},
  });
  builder.function({.meta = {.return_type = i32,
                             .param_types = {},
                             .name = strings.intern("main"),
                             .path = str::EMPTY_STRING_ID,
                             .kind = SymbolKind::Free,
                             .generics = {}},
                    .blocks = {block, 1}});
  const Storage storage = std::move(builder).build().unwrap().unwrap();
  const WriteInput input{
      .storage = &storage,
      .strings = &strings,
      .instr_spans = {},
      .files = {},
      .addr_names = {},
      .summary = {},
      .prelude_functions = 0,
      .width = PointerWidth::W64,
      .compiler_version = "0.0.0-test",
  };
  const std::vector<u8> bytes = serialize(input);

  base::Result<LoadedIr, IrLoadError> loaded = deserialize(bytes);
  CHECK(loaded.is_ok());
  if (loaded.is_err()) {
    return;
  }
  LoadedIr package = std::move(loaded).unwrap();
  const Storage& read = *package.storage;
  CHECK(read.inline_asms().size() == 1);
  CHECK(read.inline_asm_operands().size() == 1);
  CHECK(read.inline_asm_clobbers().size() == 1);

  LoadedInput reinput(package);
  CHECK(serialize(reinput.input) == bytes);
}

TEST_CASE("A type parameter survives the binary form") {
  // The parameter's index is the payload, not a table row, so the
  // round trip has to keep it.
  ir::SymbolTable strings;
  const Storage storage = test::composite_storage(strings);
  const std::vector<u8> bytes = test::composite_bytes(strings, storage);
  base::Result<LoadedIr, IrLoadError> loaded = deserialize(bytes);
  CHECK(loaded.is_ok());
  if (loaded.is_err()) {
    return;
  }
  LoadedIr package = std::move(loaded).unwrap();
  const Storage& read = *package.storage;
  bool found = false;
  for (TypeIdx idx(0); idx.idx < read.types().size(); ++idx) {
    const TypeNode& node = read.types()[idx];
    if (node.tag != TypeTag::Param) {
      continue;
    }
    found = true;
    CHECK(node.as_param().value == 0);
  }
  CHECK(found);
}

TEST_CASE("A parametric callee and drop survive the binary form") {
  // The parametric form's tables and the operand that names a callee
  // the specialization resolves.
  ir::SymbolTable strings;
  ir::StorageBuilder builder;
  const TypeIdx void_ty = builder.primitive(TypeTag::Void);
  const TypeIdx param = builder.param_type(0);
  TypeSeq call_params;
  call_params.push(param);
  const TypeIdx call_sig = builder.func_type(call_params.finish(), void_ty);

  const ParametricCalleeIdx generic = builder.parametric_callee({
      .kind = ParametricCalleeKind::Generic,
      .function = FunctionIdx(0),
      .args = {param, 1},
  });
  (void)builder.parametric_callee({
      .kind = ParametricCalleeKind::Dispatch,
      .spec = strings.intern("Display"),
      .method = strings.intern("show"),
      .args = {param, 1},
  });

  const RegisterIdx v0(0);
  builder.reg({.type = param, .def_idx = InstructionIdx::invalid()});
  const BlockParamIdx bp = builder.block_param({.type = param, .reg = v0});
  const OperandIdx place = builder.operand(Operand::from_register(v0, param));
  const OperandIdx callee_op =
      builder.operand(Operand::from_parametric_callee(generic, call_sig));
  // The call's argument, in the operand row right after its callee.
  builder.operand(Operand::from_register(v0, param));
  const InstructionIdx drop = builder.instr({
      .op = Opcode::ParametricDrop,
      .flags = {},
      .dst = RegisterIdx::invalid(),
      .measure = TypeIdx::invalid(),
      .operands = {place, 1},
  });
  const InstructionIdx call = builder.instr({
      .op = Opcode::Call,
      .flags = {},
      .dst = RegisterIdx::invalid(),
      .measure = TypeIdx::invalid(),
      .operands = {callee_op, 2},
  });
  const InstructionIdx ret = builder.instr({
      .op = Opcode::Ret,
      .flags = {},
      .dst = RegisterIdx::invalid(),
      .measure = TypeIdx::invalid(),
      .operands = {},
  });
  (void)call;
  (void)ret;
  const BlockIdx block =
      builder.block({.instrs = {drop, 3}, .block_params = {bp, 1}});
  builder.function({.meta = {.return_type = void_ty,
                             .param_types = {param, 1},
                             .name = strings.intern("f"),
                             .path = str::EMPTY_STRING_ID,
                             .kind = SymbolKind::Free,
                             .generics = TypeIdxRange{}},
                    .blocks = {block, 1}});
  builder.add_parametric_function(FunctionIdx(0));

  const Storage storage = std::move(builder).build().unwrap().unwrap();
  const WriteInput input{
      .storage = &storage,
      .strings = &strings,
      .instr_spans = {},
      .files = {},
      .addr_names = {},
      .summary = {},
      .prelude_functions = 0,
      .width = PointerWidth::W64,
      .compiler_version = "0.0.0-test",
  };
  const std::vector<u8> bytes = serialize(input);
  base::Result<LoadedIr, IrLoadError> loaded = deserialize(bytes);
  if (loaded.is_err()) {
    const IrLoadError kind = std::move(loaded).unwrap_err();
    CHECK_MESSAGE(false, "load error ", static_cast<i32>(kind));
    return;
  }
  LoadedIr package = std::move(loaded).unwrap();
  const Storage& read = *package.storage;

  CHECK(read.parametric_functions().size() == 1);
  CHECK(read.parametric_functions()[0].idx == 0);
  CHECK(read.parametric_callees().size() == 2);
  const ParametricCallee& read_generic =
      read.parametric_callees()[ParametricCalleeIdx(0)];
  CHECK(read_generic.kind == ParametricCalleeKind::Generic);
  CHECK(read_generic.function.idx == 0);
  CHECK(read_generic.args.size() == 1);
  CHECK(read.types()[read_generic.args.head()].tag == TypeTag::Param);
  const ParametricCallee& read_dispatch =
      read.parametric_callees()[ParametricCalleeIdx(1)];
  CHECK(read_dispatch.kind == ParametricCalleeKind::Dispatch);
  CHECK(read_dispatch.spec != str::INVALID_STRING_POOL_ID);
  CHECK(read_dispatch.method != str::INVALID_STRING_POOL_ID);
  CHECK(read_dispatch.args.size() == 1);

  const Function& fn = read.functions()[FunctionIdx(0)];
  bool saw_drop = false;
  bool saw_call = false;
  for (const InstructionIdx iidx : read.blocks()[fn.blocks.head()].instrs) {
    const Instruction& instr = read.instrs()[iidx];
    if (instr.op == Opcode::ParametricDrop) {
      saw_drop = true;
    }
    if (instr.op == Opcode::Call) {
      const Operand& head = read.operands()[instr.operands.head()];
      CHECK(head.is<ParametricCalleeIdx>());
      if (head.is<ParametricCalleeIdx>()) {
        saw_call =
            read.parametric_callees()[head.as_parametric_callee()].kind ==
            ParametricCalleeKind::Generic;
      }
    }
  }
  CHECK(saw_drop);
  CHECK(saw_call);
}

TEST_CASE("A corrupt binary form is refused") {
  ir::SymbolTable strings;
  const Storage storage = test::composite_storage(strings);
  const std::vector<u8> bytes = test::composite_bytes(strings, storage);
  const std::span<const u8> file(bytes);

  {
    // Truncation, in the header and in the middle.
    CHECK(deserialize(file.first(10)).is_err());
    CHECK(deserialize(file.first(bytes.size() - 1)).is_err());
  }
  {
    std::vector<u8> broken = bytes;
    broken[0] = 'B';
    CHECK(std::move(deserialize(broken)).unwrap_err() == IrLoadError::BadMagic);
  }
  {
    std::vector<u8> broken = bytes;
    // A major version this reader does not know.
    broken[4] = static_cast<u8>(ir::binary::MAJOR + 1);
    reseal(broken);
    CHECK(std::move(deserialize(broken)).unwrap_err() ==
          IrLoadError::UnsupportedVersion);
  }
  {
    std::vector<u8> broken = bytes;
    broken[8] = 0;  // Little-endian flag cleared.
    reseal(broken);
    CHECK(std::move(deserialize(broken)).unwrap_err() == IrLoadError::BadFlags);
  }
  {
    // The second section starts where the first does.
    std::vector<u8> broken = bytes;
    const usize version_len = test::read_u32(file, 16);
    const usize table_at = 20 + version_len + 8;
    const u64 first_offset = test::read_u64(file, table_at + 8);
    for (u32 i = 0; i < 8; ++i) {
      broken[table_at + 24 + 8 + i] = static_cast<u8>(first_offset >> (8 * i));
    }
    reseal(broken);
    CHECK(std::move(deserialize(broken)).unwrap_err() ==
          IrLoadError::BadSection);
  }
  {
    // A span count that is neither zero nor the instruction count.
    std::vector<u8> broken = bytes;
    const usize spans_at = test::section_at(file, binary::Section::Spans);
    broken[spans_at] = 3;
    reseal(broken);
    CHECK(std::move(deserialize(broken)).unwrap_err() == IrLoadError::BadShape);
  }
  {
    // A register row whose definition index leaves the instruction
    // table: the overlay dereferences it, so the verifier refuses.
    std::vector<u8> broken = bytes;
    const usize registers_at =
        test::section_at(file, binary::Section::Registers);
    // The first record's definition word, after the section's count.
    broken[registers_at + 8] = 0x7F;
    broken[registers_at + 9] = 0xFF;
    broken[registers_at + 10] = 0xFF;
    broken[registers_at + 11] = 0xFF;
    reseal(broken);
    CHECK(std::move(deserialize(broken)).unwrap_err() ==
          IrLoadError::Verification);
  }
  {
    // A composite payload that addresses no row: the verifier refuses.
    std::vector<u8> broken = bytes;
    const usize types_at = test::section_at(file, binary::Section::Types);
    const u32 type_count = test::read_u32(broken, types_at);
    bool patched = false;
    for (u32 i = 0; i < type_count; ++i) {
      const usize at = types_at + 4 + static_cast<usize>(i) * 8;
      if (broken[at] == static_cast<u8>(TypeTag::Struct)) {
        broken[at + 4] = 0xFF;
        broken[at + 5] = 0xFF;
        patched = true;
        break;
      }
    }
    CHECK(patched);
    reseal(broken);
    CHECK(std::move(deserialize(broken)).unwrap_err() ==
          IrLoadError::Verification);
  }
  {
    // A string count the section cannot hold, which would otherwise ask
    // for an allocation of the count's size.
    std::vector<u8> broken = bytes;
    const usize strings_at = test::section_at(file, binary::Section::Strings);
    broken[strings_at] = 0xFF;
    broken[strings_at + 1] = 0xFF;
    broken[strings_at + 2] = 0xFF;
    broken[strings_at + 3] = 0x7F;
    reseal(broken);
    CHECK(std::move(deserialize(broken)).unwrap_err() == IrLoadError::BadShape);
  }
  {
    // An operand tag the format does not define.
    std::vector<u8> broken = bytes;
    const usize operands_at = test::section_at(file, binary::Section::Operands);
    broken[operands_at + 4] = 0xEE;
    reseal(broken);
    CHECK(std::move(deserialize(broken)).unwrap_err() == IrLoadError::BadShape);
  }
  {
    // One byte inside a section payload: every structural reader accepts
    // it, and only the footer says the file is not the one written.
    // Without the check this loaded with a corrupted name.
    std::vector<u8> broken = bytes;
    const usize strings_at = test::section_at(file, binary::Section::Strings);
    broken[strings_at + 8] ^= 0x01;
    CHECK(std::move(deserialize(broken)).unwrap_err() ==
          IrLoadError::BadChecksum);
  }
}

TEST_CASE("The FILES section keeps the content hashes it was given") {
  ir::SymbolTable strings;
  const Storage storage = test::composite_storage(strings);
  const std::array<base::Digest128, 1> hashes{
      base::Digest128{0x0123'4567'89ab'cdefull, 0x0fed'cba9'8765'4321ull}};
  const std::vector<u8> bytes = test::composite_bytes(strings, storage, hashes);
  base::Result<LoadedIr, IrLoadError> loaded = deserialize(bytes);
  CHECK(loaded.is_ok());
  if (!loaded.is_ok()) {
    return;
  }
  const std::vector<base::Digest128>& written = loaded.value().file_hashes;
  CHECK(written.size() == 1);
  if (written.size() == 1) {
    // The writer echoes what it is handed; computing the hash of a
    // source's bytes is the caller's business.
    CHECK(written[0] == hashes[0]);
  }
}

TEST_CASE("The reader hands back the identity the writer computed") {
  ir::SymbolTable strings;
  const Storage storage = test::composite_storage(strings);
  const std::array<base::Digest128, 1> hashes{
      base::Digest128{0x0123'4567'89ab'cdefull, 0x0fed'cba9'8765'4321ull}};
  const std::vector<u8> bytes = test::composite_bytes(strings, storage, hashes);
  base::Result<LoadedIr, IrLoadError> loaded = deserialize(bytes);
  CHECK(loaded.is_ok());
  if (!loaded.is_ok()) {
    return;
  }
  // The digest is over the same tables the reader just rebuilt, so a
  // cache compares one number instead of walking them.
  const std::array<std::string_view, 1> names{"main.al"};
  CHECK(loaded.value().identity ==
        identity_digest(FileTable{.names = names, .hashes = hashes},
                        PointerWidth::W64, "0.0.0-test"));
}

TEST_CASE("A summary section reads back the package's surface") {
  ir::SymbolTable strings;
  const Storage storage = test::composite_storage(strings);
  const std::vector<SummaryField> string_fields{
      SummaryField{strings.intern("data"), true},
      SummaryField{strings.intern("len"), false}};
  const std::array<SummaryEntry, 4> summary{
      SummaryEntry{.function = FunctionIdx(0),
                   .name = strings.intern("main"),
                   .path = strings.intern(""),
                   .symbol = strings.intern("_A1f0:main"),
                   .kind = SummaryKind::Free},
      SummaryEntry{.function = FunctionIdx(base::INVALID_IDX),
                   .name = strings.intern("make"),
                   .path = strings.intern("string"),
                   .kind = SummaryKind::Free,
                   .needs_body = true},
      SummaryEntry{.type = TypeIdx(3),
                   .name = strings.intern("String"),
                   .path = strings.intern("string"),
                   .fields = string_fields,
                   .kind = SummaryKind::Struct},
      SummaryEntry{.function = FunctionIdx(0),
                   .name = strings.intern("push"),
                   .path = strings.intern("string"),
                   .symbol = strings.intern("_A1m3:string4:push"),
                   .owner = TypeIdx(3),
                   .kind = SummaryKind::Method},
  };
  const std::vector<u8> bytes =
      test::composite_bytes(strings, storage, /*hashes=*/{}, summary);
  const std::span<const u8> file(bytes);

  // The section is written after the identity, where the kinds order
  // puts it.
  const usize version_len = test::read_u32(file, 16);
  const usize count = test::read_u64(file, 20 + version_len);
  bool summary_listed = false;
  for (usize i = 0; i < count; ++i) {
    if (test::read_u32(file, 20 + version_len + 8 + i * 24) ==
        static_cast<u32>(binary::Section::Summary)) {
      summary_listed = true;
    }
  }
  CHECK(summary_listed);

  base::Result<LoadedIr, IrLoadError> loaded = deserialize(bytes);
  CHECK(loaded.is_ok());
  if (loaded.is_err()) {
    return;
  }
  LoadedIr package = std::move(loaded).unwrap();
  CHECK(package.summary.size() == 4);
  if (package.summary.size() != 4) {
    return;
  }
  CHECK(package.summary[0].function.idx == 0);
  CHECK(package.strings->get(package.summary[0].name) == "main");
  CHECK(package.strings->get(package.summary[0].path).empty());
  CHECK(package.strings->get(package.summary[0].symbol) == "_A1f0:main");
  CHECK(package.summary[0].kind == SummaryKind::Free);
  CHECK_FALSE(package.summary[0].needs_body);
  CHECK_FALSE(package.summary[1].function.is_valid());
  CHECK(package.strings->get(package.summary[1].name) == "make");
  CHECK(package.strings->get(package.summary[1].path) == "string");
  CHECK(package.summary[1].kind == SummaryKind::Free);
  CHECK(package.summary[1].needs_body);
  // A nominal row names a type rather than code.
  CHECK(package.summary[2].type.idx == 3);
  CHECK_FALSE(package.summary[2].function.is_valid());
  CHECK(package.strings->get(package.summary[2].name) == "String");
  CHECK(package.summary[2].kind == SummaryKind::Struct);
  CHECK_FALSE(package.summary[2].needs_body);
  // A struct row carries the names its declaration's fields go by, in
  // declaration order.
  CHECK(package.summary[2].fields.size() == 2);
  if (package.summary[2].fields.size() == 2) {
    CHECK(package.strings->get(package.summary[2].fields[0].name) == "data");
    CHECK(package.summary[2].fields[0].is_pub);
    CHECK(package.strings->get(package.summary[2].fields[1].name) == "len");
    CHECK_FALSE(package.summary[2].fields[1].is_pub);
  }
  // Every row without fields keeps the section free of runs.
  CHECK(package.summary[0].fields.empty());
  CHECK(package.summary[1].fields.empty());
  // A method row names the nominal it belongs to.
  CHECK(package.summary[3].owner.idx == 3);
  CHECK(package.summary[3].kind == SummaryKind::Method);
  CHECK_FALSE(package.summary[3].needs_body);
  CHECK_FALSE(package.summary[0].owner.is_valid());

  // Reading and writing again produces the bytes it read, summary and
  // all: a dependent that reads and forwards keeps the surface.
  LoadedInput input(package);
  CHECK(serialize(input.input) == bytes);
}

TEST_CASE("A corrupt summary is refused") {
  ir::SymbolTable strings;
  const Storage storage = test::composite_storage(strings);
  const std::array<SummaryEntry, 1> summary{
      SummaryEntry{.function = FunctionIdx(0),
                   .name = strings.intern("main"),
                   .path = strings.intern(""),
                   .kind = SummaryKind::Free},
  };
  const std::vector<u8> bytes =
      test::composite_bytes(strings, storage, /*hashes=*/{}, summary);
  const std::span<const u8> file(bytes);
  {
    // A function index no table row answers.
    std::vector<u8> broken = bytes;
    const usize summary_at = test::section_at(file, binary::Section::Summary);
    broken[summary_at + 4] = 9;
    reseal(broken);
    CHECK(std::move(deserialize(broken)).unwrap_err() == IrLoadError::BadShape);
  }
  {
    // A symbol kind outside the enum.
    std::vector<u8> broken = bytes;
    const usize summary_at = test::section_at(file, binary::Section::Summary);
    broken[summary_at + 16] = 99;
    reseal(broken);
    CHECK(std::move(deserialize(broken)).unwrap_err() == IrLoadError::BadShape);
  }
}

}  // namespace ir

TEST_CASE("Field layout hints survive a binary round trip") {
  ir::SymbolTable strings;
  ir::StorageBuilder builder;
  const ir::TypeIdx byte = builder.primitive(ir::TypeTag::U8);
  ir::TypeSeq fields;
  fields.push(byte);
  const ir::TypeIdx st = builder.reserve_struct(strings.intern("S"));
  builder.fill_struct(
      st, fields.finish(), ir::TypeIdxRange{},
      ir::TypeLayoutHints{.min_align = 16},
      std::vector<ir::TypeLayoutHints>{ir::TypeLayoutHints{.max_align = 1}});
  const ir::Storage storage = std::move(builder).build().unwrap().unwrap();
  const ir::WriteInput input{.storage = &storage,
                             .strings = &strings,
                             .instr_spans = {},
                             .files = {.names = {}, .hashes = {}},
                             .addr_names = {},
                             .summary = {},
                             .compiler_version = "0.0.0-test"};
  const std::vector<u8> bytes = serialize(input);
  const auto loaded = ir::deserialize(bytes);
  CHECK(loaded.is_ok());
  if (loaded.is_err()) {
    return;
  }
  const ir::Storage& read = *loaded.value().storage;
  ir::TypeIdx loaded_st = ir::TypeIdx(base::INVALID_IDX);
  for (u32 i = 0; i < read.types().size(); ++i) {
    if (read.types()[ir::TypeIdx(i)].tag == ir::TypeTag::Struct) {
      loaded_st = ir::TypeIdx(i);
      break;
    }
  }
  CHECK(loaded_st.is_valid());
  if (!loaded_st.is_valid()) {
    return;
  }
  const ir::StructType& shape =
      read.struct_types()[read.types()[loaded_st].as_struct()];
  CHECK(shape.hints.min_align == 16);
  CHECK(shape.field_hints.size() == 1);
  CHECK(read.layout_hints()[shape.field_hints.head().idx].max_align == 1);
  CHECK(ir::type_layout(read.state(), loaded_st, ir::PointerWidth::W64).align ==
        16);
}
