// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "ir/verifier.h"

#include <utility>

#include "diag/diagnostic.h"
#include "diag/stage.h"
#include "doctest/doctest.h"
#include "fpag/base/idx.h"
#include "fpag/str/string_pool_id.h"
#include "ir/common.h"
#include "ir/external_function.h"
#include "ir/function.h"
#include "ir/opcode.h"
#include "ir/operand.h"
#include "ir/parametric.h"
#include "ir/seq_builder.h"
#include "ir/storage.h"
#include "ir/storage_builder.h"
#include "ir/type.h"

namespace ir {

namespace {

// Builds a minimal valid storage: one function with a single block
// [Alloca r0, Ret r0].
Storage valid_storage() {
  StorageBuilder builder;
  InstrSeq instrs;

  const ImmutableIdx imm = builder.immutable(
      {.type = primitive_idx(TypeTag::I32), .data = {.i32_value = 1}});
  const OperandIdx alloc_arg = builder.operand(
      Operand::from_immutable(imm, primitive_idx(TypeTag::I32)));

  const RegisterIdx ret_reg(0);
  const InstructionIdx inst_alloc = builder.instr({
      .op = Opcode::Alloca,
      .flags = {},
      .dst = ret_reg,
      .measure = ir::TypeIdx::invalid(),
      .operands = {alloc_arg, 1},
  });
  instrs.push(inst_alloc);
  builder.reg({.type = primitive_idx(TypeTag::I32), .def_idx = inst_alloc});

  const OperandIdx ret_arg = builder.operand(
      Operand::from_register(ret_reg, primitive_idx(TypeTag::I32)));
  const InstructionIdx inst_ret = builder.instr({
      .op = Opcode::Ret,
      .flags = {},
      .dst = RegisterIdx(base::INVALID_IDX),
      .measure = ir::TypeIdx::invalid(),
      .operands = {ret_arg, 1},
  });
  instrs.push(inst_ret);

  const BlockIdx block = builder.block({
      .instrs = instrs.finish(),
      .block_params = {},
  });
  builder.function({
      .meta = {.return_type = primitive_idx(TypeTag::I32),
               .param_types = {},
               .name = str::EMPTY_STRING_ID,
               .path = str::EMPTY_STRING_ID,
               .kind = SymbolKind::Foreign,
               .generics = TypeIdxRange{}},
      .blocks = {block, 1},
  });
  return std::move(builder).build().unwrap().unwrap();
}

FunctionMeta void_meta() {
  return FunctionMeta{.return_type = primitive_idx(TypeTag::Void),
                      .param_types = {},
                      .name = str::EMPTY_STRING_ID,
                      .path = str::EMPTY_STRING_ID,
                      .kind = SymbolKind::Foreign,
                      .generics = TypeIdxRange{}};
}

// A state whose table holds the pre-interned primitive slots and then
// `node`: the shape a type table built through the builder has.
StorageState state_with(TypeNode node) {
  StorageState state;
  for (u32 i = 0; i < PRIMITIVE_TYPE_COUNT; ++i) {
    state.types.emplace_back(TypeNode{});
  }
  state.types.emplace_back(node);
  return state;
}

VerificationErrorKind check(Storage&& storage) {
  VerificationResult result = verify_storage(storage);
  CHECK(result.is_err());
  if (!result.is_err()) {
    return VerificationErrorKind::UnterminatedBlock;
  }
  return std::move(result).unwrap_err().kind;
}

// build() verifies, so invalid builder output surfaces as a build
// error: assert the failure kind directly.
void check_invalid(base::Result<VerifiedStorage, VerificationError>&& result,
                   VerificationErrorKind expected) {
  CHECK(result.is_err());
  if (result.is_err()) {
    CHECK(std::move(result).unwrap_err().kind == expected);
  }
}

}  // namespace

TEST_CASE("Verify valid storage") {
  const Storage storage = valid_storage();
  CHECK(verify_storage(storage).is_ok());
}

TEST_CASE("Verify unterminated block") {
  StorageBuilder builder;
  const ImmutableIdx imm = builder.immutable(
      {.type = primitive_idx(TypeTag::I32), .data = {.i32_value = 1}});
  const OperandIdx arg = builder.operand(
      Operand::from_immutable(imm, primitive_idx(TypeTag::I32)));
  const InstructionIdx inst = builder.instr({
      .op = Opcode::Alloca,
      .flags = {},
      .dst = RegisterIdx(0),
      .measure = ir::TypeIdx::invalid(),
      .operands = {arg, 1},
  });
  builder.reg({.type = primitive_idx(TypeTag::I32), .def_idx = inst});
  const BlockIdx block = builder.block({
      .instrs = {inst, 1},
      .block_params = {},
  });
  builder.function({
      .meta = void_meta(),
      .blocks = {block, 1},
  });
  check_invalid(std::move(builder).build(),
                VerificationErrorKind::UnterminatedBlock);
}

TEST_CASE("A failed build hands back the unverified tables") {
  StorageBuilder builder;
  const ImmutableIdx imm = builder.immutable(
      {.type = primitive_idx(TypeTag::I32), .data = {.i32_value = 1}});
  const OperandIdx arg = builder.operand(
      Operand::from_immutable(imm, primitive_idx(TypeTag::I32)));
  const InstructionIdx inst = builder.instr({
      .op = Opcode::Alloca,
      .flags = {},
      .dst = RegisterIdx(0),
      .measure = ir::TypeIdx::invalid(),
      .operands = {arg, 1},
  });
  builder.reg({.type = primitive_idx(TypeTag::I32), .def_idx = inst});
  const BlockIdx block = builder.block({
      .instrs = {inst, 1},
      .block_params = {},
  });
  builder.function({
      .meta = void_meta(),
      .blocks = {block, 1},
  });
  StorageState recovered;
  check_invalid(std::move(builder).build(&recovered),
                VerificationErrorKind::UnterminatedBlock);
  CHECK(!recovered.types.empty());
  CHECK(!recovered.functions.empty());
}

TEST_CASE("Verify misplaced terminator") {
  StorageBuilder builder;
  InstrSeq instrs;
  const ImmutableIdx imm = builder.immutable(
      {.type = primitive_idx(TypeTag::I32), .data = {.i32_value = 1}});
  const OperandIdx alloc_arg = builder.operand(
      Operand::from_immutable(imm, primitive_idx(TypeTag::I32)));
  const InstructionIdx inst_alloc = builder.instr({
      .op = Opcode::Alloca,
      .flags = {},
      .dst = RegisterIdx(0),
      .measure = ir::TypeIdx::invalid(),
      .operands = {alloc_arg, 1},
  });
  instrs.push(inst_alloc);
  builder.reg({.type = primitive_idx(TypeTag::I32), .def_idx = inst_alloc});
  const OperandIdx ret_arg = builder.operand(
      Operand::from_register(RegisterIdx(0), primitive_idx(TypeTag::I32)));
  const InstructionIdx inst_ret1 = builder.instr({
      .op = Opcode::Ret,
      .flags = {},
      .dst = RegisterIdx(base::INVALID_IDX),
      .measure = ir::TypeIdx::invalid(),
      .operands = {ret_arg, 1},
  });
  instrs.push(inst_ret1);
  const OperandIdx ret_arg2 = builder.operand(
      Operand::from_register(RegisterIdx(0), primitive_idx(TypeTag::I32)));
  const InstructionIdx inst_ret2 = builder.instr({
      .op = Opcode::Ret,
      .flags = {},
      .dst = RegisterIdx(base::INVALID_IDX),
      .measure = ir::TypeIdx::invalid(),
      .operands = {ret_arg2, 1},
  });
  instrs.push(inst_ret2);
  const BlockIdx block = builder.block({
      .instrs = instrs.finish(),
      .block_params = {},
  });
  builder.function({
      .meta = void_meta(),
      .blocks = {block, 1},
  });
  check_invalid(std::move(builder).build(),
                VerificationErrorKind::MisplacedTerminator);
}

TEST_CASE("Verify unknown operand tag") {
  StorageBuilder builder;
  Operand unknown{Operand::Payload{}, primitive_idx(TypeTag::Void)};
  const OperandIdx oidx = builder.operand(std::move(unknown));
  const InstructionIdx inst = builder.instr({
      .op = Opcode::Ret,
      .flags = {},
      .dst = RegisterIdx(base::INVALID_IDX),
      .measure = ir::TypeIdx::invalid(),
      .operands = {oidx, 1},
  });
  const BlockIdx block = builder.block({
      .instrs = {inst, 1},
      .block_params = {},
  });
  builder.function({
      .meta = void_meta(),
      .blocks = {block, 1},
  });
  check_invalid(std::move(builder).build(),
                VerificationErrorKind::UnknownOperandTag);
}

TEST_CASE("Verify undefined register") {
  StorageBuilder builder;
  // Register 1 exists but is never defined or bound.
  builder.reg({.type = primitive_idx(TypeTag::I32),
               .def_idx = InstructionIdx(base::INVALID_IDX)});
  builder.reg({.type = primitive_idx(TypeTag::I32),
               .def_idx = InstructionIdx(base::INVALID_IDX)});
  const OperandIdx arg = builder.operand(
      Operand::from_register(RegisterIdx(1), primitive_idx(TypeTag::I32)));
  const InstructionIdx inst = builder.instr({
      .op = Opcode::Ret,
      .flags = {},
      .dst = RegisterIdx(base::INVALID_IDX),
      .measure = ir::TypeIdx::invalid(),
      .operands = {arg, 1},
  });
  const BlockIdx block = builder.block({
      .instrs = {inst, 1},
      .block_params = {},
  });
  builder.function({
      .meta = {.return_type = primitive_idx(TypeTag::I32),
               .param_types = {},
               .name = str::EMPTY_STRING_ID,
               .path = str::EMPTY_STRING_ID,
               .kind = SymbolKind::Foreign,
               .generics = TypeIdxRange{}},
      .blocks = {block, 1},
  });
  check_invalid(std::move(builder).build(),
                VerificationErrorKind::UndefinedRegister);
}

TEST_CASE("Verify an operand naming a register of another type") {
  StorageBuilder builder;
  InstrSeq instrs;
  const ImmutableIdx imm = builder.immutable(
      {.type = primitive_idx(TypeTag::I32), .data = {.i32_value = 1}});
  const OperandIdx alloc_arg = builder.operand(
      Operand::from_immutable(imm, primitive_idx(TypeTag::I32)));
  const InstructionIdx inst_alloc = builder.instr({
      .op = Opcode::Alloca,
      .flags = {},
      .dst = RegisterIdx(0),
      .measure = ir::TypeIdx::invalid(),
      .operands = {alloc_arg, 1},
  });
  instrs.push(inst_alloc);
  builder.reg({.type = primitive_idx(TypeTag::I32), .def_idx = inst_alloc});
  // The register's row declares i32 while the operand naming it declares
  // i64: a reader taking the operand's type reads half a word past it.
  const OperandIdx ret_arg = builder.operand(
      Operand::from_register(RegisterIdx(0), primitive_idx(TypeTag::I64)));
  const InstructionIdx inst_ret = builder.instr({
      .op = Opcode::Ret,
      .flags = {},
      .dst = RegisterIdx(base::INVALID_IDX),
      .measure = ir::TypeIdx::invalid(),
      .operands = {ret_arg, 1},
  });
  instrs.push(inst_ret);
  const BlockIdx block = builder.block({
      .instrs = instrs.finish(),
      .block_params = {},
  });
  builder.function({
      .meta = {.return_type = primitive_idx(TypeTag::I32),
               .param_types = {},
               .name = str::EMPTY_STRING_ID,
               .path = str::EMPTY_STRING_ID,
               .kind = SymbolKind::Foreign,
               .generics = TypeIdxRange{}},
      .blocks = {block, 1},
  });
  check_invalid(std::move(builder).build(),
                VerificationErrorKind::OperandTypeMismatch);
}

TEST_CASE("Verify an operand naming a str register as a word") {
  StorageBuilder builder;
  InstrSeq instrs;
  const ImmutableIdx imm = builder.immutable(
      {.type = primitive_idx(TypeTag::I32), .data = {.i32_value = 1}});
  const OperandIdx alloc_arg = builder.operand(
      Operand::from_immutable(imm, primitive_idx(TypeTag::I32)));
  const InstructionIdx inst_alloc = builder.instr({
      .op = Opcode::Alloca,
      .flags = {},
      .dst = RegisterIdx(0),
      .measure = ir::TypeIdx::invalid(),
      .operands = {alloc_arg, 1},
  });
  instrs.push(inst_alloc);
  builder.reg({.type = primitive_idx(TypeTag::Str), .def_idx = inst_alloc});
  // The register rides as a data pointer and a length while the operand
  // naming it declares one word: a reader taking the operand's type reads
  // past the end of the pair.
  const OperandIdx ret_arg = builder.operand(
      Operand::from_register(RegisterIdx(0), primitive_idx(TypeTag::I32)));
  const InstructionIdx inst_ret = builder.instr({
      .op = Opcode::Ret,
      .flags = {},
      .dst = RegisterIdx(base::INVALID_IDX),
      .measure = ir::TypeIdx::invalid(),
      .operands = {ret_arg, 1},
  });
  instrs.push(inst_ret);
  const BlockIdx block = builder.block({
      .instrs = instrs.finish(),
      .block_params = {},
  });
  builder.function({
      .meta = {.return_type = primitive_idx(TypeTag::I32),
               .param_types = {},
               .name = str::EMPTY_STRING_ID,
               .path = str::EMPTY_STRING_ID,
               .kind = SymbolKind::Foreign,
               .generics = TypeIdxRange{}},
      .blocks = {block, 1},
  });
  check_invalid(std::move(builder).build(),
                VerificationErrorKind::OperandTypeMismatch);
}

TEST_CASE("Verify a reference whose payload is outside the table") {
  TypeNode referencing{};
  referencing.tag = TypeTag::Ref;
  referencing.data.set(RefTypeIdx(0));
  CHECK(check(Storage(state_with(referencing))) ==
        VerificationErrorKind::TypeMetadataOutOfRange);

  TypeNode outward{};
  outward.tag = TypeTag::MutRef;
  outward.data.set(RefTypeIdx(0));
  StorageState pointing_outside = state_with(outward);
  pointing_outside.ref_types.emplace_back(RefType{.pointee = TypeIdx(1000)});
  CHECK(check(Storage(std::move(pointing_outside))) ==
        VerificationErrorKind::TypeIdxOutOfRange);
}

TEST_CASE("Verify redefined register") {
  StorageBuilder builder;
  InstrSeq instrs;
  const ImmutableIdx imm = builder.immutable(
      {.type = primitive_idx(TypeTag::I32), .data = {.i32_value = 1}});
  const OperandIdx arg = builder.operand(
      Operand::from_immutable(imm, primitive_idx(TypeTag::I32)));
  const InstructionIdx inst1 = builder.instr({
      .op = Opcode::Alloca,
      .flags = {},
      .dst = RegisterIdx(0),
      .measure = ir::TypeIdx::invalid(),
      .operands = {arg, 1},
  });
  instrs.push(inst1);
  const OperandIdx arg2 = builder.operand(
      Operand::from_immutable(imm, primitive_idx(TypeTag::I32)));
  const InstructionIdx inst2 = builder.instr({
      .op = Opcode::Alloca,
      .flags = {},
      .dst = RegisterIdx(0),
      .measure = ir::TypeIdx::invalid(),
      .operands = {arg2, 1},
  });
  instrs.push(inst2);
  builder.reg({.type = primitive_idx(TypeTag::I32), .def_idx = inst1});
  const OperandIdx ret_arg = builder.operand(
      Operand::from_register(RegisterIdx(0), primitive_idx(TypeTag::I32)));
  const InstructionIdx inst_ret = builder.instr({
      .op = Opcode::Ret,
      .flags = {},
      .dst = RegisterIdx(base::INVALID_IDX),
      .measure = ir::TypeIdx::invalid(),
      .operands = {ret_arg, 1},
  });
  instrs.push(inst_ret);
  const BlockIdx block = builder.block({
      .instrs = instrs.finish(),
      .block_params = {},
  });
  builder.function({
      .meta = void_meta(),
      .blocks = {block, 1},
  });
  check_invalid(std::move(builder).build(),
                VerificationErrorKind::RedefinedRegister);
}

TEST_CASE("Verify invalid callee") {
  StorageBuilder builder;
  InstrSeq instrs;
  const ImmutableIdx imm = builder.immutable(
      {.type = primitive_idx(TypeTag::I32), .data = {.i32_value = 0}});
  const OperandIdx head = builder.operand(
      Operand::from_immutable(imm, primitive_idx(TypeTag::I32)));
  const InstructionIdx inst = builder.instr({
      .op = Opcode::Call,
      .flags = {},
      .dst = RegisterIdx(base::INVALID_IDX),
      .measure = ir::TypeIdx::invalid(),
      .operands = {head, 1},
  });
  instrs.push(inst);
  const OperandIdx ret_arg = builder.operand(
      Operand::from_immutable(imm, primitive_idx(TypeTag::I32)));
  const InstructionIdx inst_ret = builder.instr({
      .op = Opcode::Ret,
      .flags = {},
      .dst = RegisterIdx(base::INVALID_IDX),
      .measure = ir::TypeIdx::invalid(),
      .operands = {ret_arg, 1},
  });
  instrs.push(inst_ret);
  const BlockIdx block = builder.block({
      .instrs = instrs.finish(),
      .block_params = {},
  });
  builder.function({
      .meta = void_meta(),
      .blocks = {block, 1},
  });
  check_invalid(std::move(builder).build(),
                VerificationErrorKind::InvalidCallee);
}

TEST_CASE("Verify invalid branch target") {
  StorageBuilder builder;
  // Bind register 0 via a block param so the operand itself is valid.
  builder.reg({.type = primitive_idx(TypeTag::I32),
               .def_idx = InstructionIdx(base::INVALID_IDX)});
  const BlockParamIdx param = builder.block_param({
      .type = primitive_idx(TypeTag::I32),
      .reg = RegisterIdx(0),
  });
  const OperandIdx head = builder.operand(
      Operand::from_register(RegisterIdx(0), primitive_idx(TypeTag::I32)));
  const InstructionIdx inst = builder.instr({
      .op = Opcode::Br,
      .flags = {},
      .dst = RegisterIdx(base::INVALID_IDX),
      .measure = ir::TypeIdx::invalid(),
      .operands = {head, 1},
  });
  const BlockIdx block = builder.block({
      .instrs = {inst, 1},
      .block_params = {param, 1},
  });
  builder.function({
      .meta = void_meta(),
      .blocks = {block, 1},
  });
  check_invalid(std::move(builder).build(),
                VerificationErrorKind::InvalidBranchTarget);
}

TEST_CASE("Verify out of range indexes") {
  // Instruction operands range exceeds the operands storage.
  {
    StorageBuilder builder;
    const OperandIdx arg = builder.operand(
        Operand::from_register(RegisterIdx(0), primitive_idx(TypeTag::I32)));
    const InstructionIdx inst = builder.instr({
        .op = Opcode::Ret,
        .flags = {},
        .dst = RegisterIdx(base::INVALID_IDX),
        .measure = ir::TypeIdx::invalid(),
        .operands = {arg, 4},
    });
    const BlockIdx block = builder.block({
        .instrs = {inst, 1},
        .block_params = {},
    });
    builder.function({
        .meta = void_meta(),
        .blocks = {block, 1},
    });
    check_invalid(std::move(builder).build(),
                  VerificationErrorKind::InstrOperandsOutOfRange);
  }
  // Instruction dst exceeds the registers storage.
  {
    StorageBuilder builder;
    const ImmutableIdx imm = builder.immutable(
        {.type = primitive_idx(TypeTag::I32), .data = {.i32_value = 1}});
    const OperandIdx arg = builder.operand(
        Operand::from_immutable(imm, primitive_idx(TypeTag::I32)));
    const InstructionIdx inst = builder.instr({
        .op = Opcode::Alloca,
        .flags = {},
        .dst = RegisterIdx(7),
        .measure = ir::TypeIdx::invalid(),
        .operands = {arg, 1},
    });
    builder.reg({.type = primitive_idx(TypeTag::I32), .def_idx = inst});
    const BlockIdx block = builder.block({
        .instrs = {inst, 1},
        .block_params = {},
    });
    builder.function({
        .meta = void_meta(),
        .blocks = {block, 1},
    });
    // The block has no terminator, but dst bounds are checked first.
    check_invalid(std::move(builder).build(),
                  VerificationErrorKind::InstrDstOutOfRange);
  }
}

TEST_CASE("Verify struct and array types") {
  // Valid: struct {i32, i32} and [4 x i32] referenced from param types.
  {
    StorageBuilder builder;
    InstrSeq instrs;
    TypeSeq fields;
    const TypeIdx i32 = builder.primitive(TypeTag::I32);
    fields.push(builder.ref_type(i32));
    fields.push(builder.ref_type(i32));
    const TypeIdx st = builder.struct_type(str::EMPTY_STRING_ID,
                                           fields.finish(), ir::TypeIdxRange{});
    const TypeIdx arr = builder.array_type(i32, 4);
    TypeSeq params;
    params.push(builder.ref_type(st));
    params.push(builder.ref_type(arr));

    const ImmutableIdx one =
        builder.immutable({.type = i32, .data = {.i32_value = 1}});
    const OperandIdx alloc_arg =
        builder.operand(Operand::from_immutable(one, i32));
    const InstructionIdx inst_alloc = builder.instr({
        .op = Opcode::Alloca,
        .flags = {},
        .dst = RegisterIdx(0),
        .measure = ir::TypeIdx::invalid(),
        .operands = {alloc_arg, 1},
    });
    instrs.push(inst_alloc);
    builder.reg({.type = i32, .def_idx = inst_alloc});

    const OperandIdx ret_arg =
        builder.operand(Operand::from_immutable(one, i32));
    const InstructionIdx inst_ret = builder.instr({
        .op = Opcode::Ret,
        .flags = {},
        .dst = RegisterIdx(base::INVALID_IDX),
        .measure = ir::TypeIdx::invalid(),
        .operands = {ret_arg, 1},
    });
    instrs.push(inst_ret);
    const BlockIdx block = builder.block({
        .instrs = instrs.finish(),
        .block_params = {},
    });
    builder.function({
        .meta = {.return_type = i32,
                 .param_types = params.finish(),
                 .name = str::EMPTY_STRING_ID,
                 .path = str::EMPTY_STRING_ID,
                 .kind = SymbolKind::Foreign,
                 .generics = TypeIdxRange{}},
        .blocks = {block, 1},
    });
    Storage storage = std::move(builder).build().unwrap().unwrap();
    CHECK(verify_storage(storage).is_ok());
  }
  // Struct field range exceeds the types storage.
  {
    StorageBuilder builder;
    builder.struct_type(str::EMPTY_STRING_ID, {TypeIdx(99), 1},
                        ir::TypeIdxRange{});
    check_invalid(std::move(builder).build(),
                  VerificationErrorKind::StructFieldsOutOfRange);
  }
  // Struct node references a missing metadata entry.
  {
    StorageState state;
    TypeNode bad{};
    bad.tag = TypeTag::Struct;
    bad.data.set(StructTypeIdx(7));
    state.types.emplace_back(bad);
    Storage storage(std::move(state));
    CHECK(check(std::move(storage)) ==
          VerificationErrorKind::TypeMetadataOutOfRange);
  }
}

TEST_CASE("Verify enum types") {
  // Valid: enum with a unit variant and a payload variant.
  {
    StorageBuilder builder;
    const TypeIdx i32 = builder.primitive(TypeTag::I32);
    TypeSeq payload;
    payload.push(builder.ref_type(i32));
    EnumVariantTypeSeq variants;
    variants.push(builder.enum_variant(str::EMPTY_STRING_ID, {}));
    variants.push(builder.enum_variant(str::EMPTY_STRING_ID, payload.finish()));
    builder.enum_type(str::EMPTY_STRING_ID, variants.finish(),
                      ir::TypeIdxRange{});
    Storage storage = std::move(builder).build().unwrap().unwrap();
    CHECK(verify_storage(storage).is_ok());
  }
  // Variant range exceeds the variant storage.
  {
    StorageState state;
    state.enum_types.emplace_back(EnumType{
        .name = str::EMPTY_STRING_ID,
        .variants = {EnumVariantTypeIdx(7), 1},
        .params = {TypeIdx(0), 0},
        .hints = {},
    });
    TypeNode bad{};
    bad.tag = TypeTag::Enum;
    bad.data.set(EnumTypeIdx(0));
    state.types.emplace_back(bad);
    Storage storage(std::move(state));
    CHECK(check(std::move(storage)) ==
          VerificationErrorKind::TypeMetadataOutOfRange);
  }
  // Variant payload range exceeds the types storage.
  {
    StorageState state;
    state.enum_variant_types.emplace_back(EnumVariantType{
        .name = str::EMPTY_STRING_ID,
        .fields = {TypeIdx(99), 1},
    });
    state.enum_types.emplace_back(EnumType{
        .name = str::EMPTY_STRING_ID,
        .variants = {EnumVariantTypeIdx(0), 1},
        .params = {TypeIdx(0), 0},
        .hints = {},
    });
    TypeNode bad{};
    bad.tag = TypeTag::Enum;
    bad.data.set(EnumTypeIdx(0));
    state.types.emplace_back(bad);
    Storage storage(std::move(state));
    CHECK(check(std::move(storage)) ==
          VerificationErrorKind::EnumFieldsOutOfRange);
  }
}

TEST_CASE("Verify CondBr shapes") {
  // CondBr with a non-i1 condition reports InvalidCondBr.
  {
    StorageBuilder builder;
    const TypeIdx i32 = builder.primitive(TypeTag::I32);

    auto ret_block = [&](ImmutableIdx value) {
      OperandSeq args;
      args.push(builder.operand(Operand::from_immutable(value, i32)));
      const InstructionIdx inst =
          builder.instr({.op = Opcode::Ret,
                         .flags = {},
                         .dst = RegisterIdx(base::INVALID_IDX),
                         .measure = ir::TypeIdx::invalid(),
                         .operands = args.finish()});
      InstrSeq instrs;
      instrs.push(inst);
      return builder.block({.instrs = instrs.finish(), .block_params = {}});
    };

    const ImmutableIdx zero =
        builder.immutable({.type = i32, .data = {.i32_value = 0}});
    builder.reg({.type = i32, .def_idx = InstructionIdx(base::INVALID_IDX)});
    const BlockParamIdx param =
        builder.block_param({.type = i32, .reg = RegisterIdx(0)});
    const BlockIdx entry = builder.block({{}, {}});
    const BlockIdx then_block = ret_block(zero);
    const BlockIdx else_block = ret_block(zero);

    OperandSeq args;
    args.push(builder.operand(Operand::from_register(RegisterIdx(0), i32)));
    args.push(builder.operand(Operand::from_block(then_block, i32)));
    args.push(builder.operand(Operand::from_block(else_block, i32)));
    const InstructionIdx inst =
        builder.instr({.op = Opcode::CondBr,
                       .flags = {},
                       .dst = RegisterIdx(base::INVALID_IDX),
                       .measure = ir::TypeIdx::invalid(),
                       .operands = args.finish()});
    InstrSeq instrs;
    instrs.push(inst);
    builder.set_block_instrs(entry, instrs.finish());
    BlockParamSeq entry_params;
    entry_params.push(param);
    builder.set_block_params(entry, entry_params.finish());

    BlockSeq blocks;
    blocks.push(entry);
    blocks.push(then_block);
    blocks.push(else_block);
    builder.function({
        .meta = {.return_type = i32,
                 .param_types = {},
                 .name = str::EMPTY_STRING_ID,
                 .path = str::EMPTY_STRING_ID,
                 .kind = SymbolKind::Foreign,
                 .generics = TypeIdxRange{}},
        .blocks = blocks.finish(),
    });
    check_invalid(std::move(builder).build(),
                  VerificationErrorKind::InvalidCondBr);
  }
  // CondBr with two operands (missing a target) reports InvalidCondBr.
  {
    StorageBuilder builder;
    const TypeIdx i1 = builder.primitive(TypeTag::I1);
    builder.reg({.type = i1, .def_idx = InstructionIdx(base::INVALID_IDX)});
    const BlockParamIdx param =
        builder.block_param({.type = i1, .reg = RegisterIdx(0)});
    const BlockIdx entry = builder.block({{}, {}});
    OperandSeq args;
    args.push(builder.operand(Operand::from_register(RegisterIdx(0), i1)));
    args.push(builder.operand(Operand::from_block(entry, i1)));
    const InstructionIdx inst =
        builder.instr({.op = Opcode::CondBr,
                       .flags = {},
                       .dst = RegisterIdx(base::INVALID_IDX),
                       .measure = ir::TypeIdx::invalid(),
                       .operands = args.finish()});
    InstrSeq instrs;
    instrs.push(inst);
    builder.set_block_instrs(entry, instrs.finish());
    BlockParamSeq entry_params;
    entry_params.push(param);
    builder.set_block_params(entry, entry_params.finish());
    builder.function({
        .meta = {.return_type = i1,
                 .param_types = {},
                 .name = str::EMPTY_STRING_ID,
                 .path = str::EMPTY_STRING_ID,
                 .kind = SymbolKind::Foreign,
                 .generics = TypeIdxRange{}},
        .blocks = {entry, 1},
    });
    check_invalid(std::move(builder).build(),
                  VerificationErrorKind::InvalidCondBr);
  }
}

TEST_CASE("Verify Switch shapes") {
  // Switch with an odd operand count reports InvalidSwitch.
  {
    StorageBuilder builder;
    const TypeIdx i32 = builder.primitive(TypeTag::I32);
    builder.reg({.type = i32, .def_idx = InstructionIdx(base::INVALID_IDX)});
    const BlockParamIdx param =
        builder.block_param({.type = i32, .reg = RegisterIdx(0)});
    const BlockIdx entry = builder.block({{}, {}});
    const ImmutableIdx zero =
        builder.immutable({.type = i32, .data = {.i32_value = 0}});
    OperandSeq ret_args;
    ret_args.push(builder.operand(Operand::from_immutable(zero, i32)));
    const InstructionIdx inst_ret =
        builder.instr({.op = Opcode::Ret,
                       .flags = {},
                       .dst = RegisterIdx(base::INVALID_IDX),
                       .measure = ir::TypeIdx::invalid(),
                       .operands = ret_args.finish()});
    InstrSeq ret_instrs;
    ret_instrs.push(inst_ret);
    const BlockIdx target =
        builder.block({.instrs = ret_instrs.finish(), .block_params = {}});
    OperandSeq args;
    args.push(builder.operand(Operand::from_register(RegisterIdx(0), i32)));
    args.push(builder.operand(Operand::from_block(target, i32)));
    const ImmutableIdx one =
        builder.immutable({.type = i32, .data = {.i32_value = 1}});
    args.push(builder.operand(Operand::from_immutable(one, i32)));
    const InstructionIdx inst =
        builder.instr({.op = Opcode::Switch,
                       .flags = {},
                       .dst = RegisterIdx(base::INVALID_IDX),
                       .measure = ir::TypeIdx::invalid(),
                       .operands = args.finish()});
    InstrSeq instrs;
    instrs.push(inst);
    builder.set_block_instrs(entry, instrs.finish());
    BlockParamSeq entry_params;
    entry_params.push(param);
    builder.set_block_params(entry, entry_params.finish());
    builder.function({
        .meta = {.return_type = i32,
                 .param_types = {},
                 .name = str::EMPTY_STRING_ID,
                 .path = str::EMPTY_STRING_ID,
                 .kind = SymbolKind::Foreign,
                 .generics = TypeIdxRange{}},
        .blocks = {entry, 1},
    });
    check_invalid(std::move(builder).build(),
                  VerificationErrorKind::InvalidSwitch);
  }
  // Switch with a non-immediate case value reports InvalidSwitch.
  {
    StorageBuilder builder;
    const TypeIdx i32 = builder.primitive(TypeTag::I32);
    const ImmutableIdx one =
        builder.immutable({.type = i32, .data = {.i32_value = 1}});
    const OperandIdx size = builder.operand(Operand::from_immutable(one, i32));
    const InstructionIdx inst_alloc0 =
        builder.instr({.op = Opcode::Alloca,
                       .flags = {},
                       .dst = RegisterIdx(0),
                       .measure = ir::TypeIdx::invalid(),
                       .operands = {size, 1}});
    builder.reg({.type = i32, .def_idx = inst_alloc0});
    const InstructionIdx inst_alloc1 =
        builder.instr({.op = Opcode::Alloca,
                       .flags = {},
                       .dst = RegisterIdx(1),
                       .measure = ir::TypeIdx::invalid(),
                       .operands = {size, 1}});
    builder.reg({.type = i32, .def_idx = inst_alloc1});
    const BlockIdx entry = builder.block({{}, {}});
    OperandSeq args;
    args.push(builder.operand(Operand::from_register(RegisterIdx(0), i32)));
    args.push(builder.operand(Operand::from_block(entry, i32)));
    args.push(builder.operand(Operand::from_register(RegisterIdx(1), i32)));
    args.push(builder.operand(Operand::from_block(entry, i32)));
    const InstructionIdx inst =
        builder.instr({.op = Opcode::Switch,
                       .flags = {},
                       .dst = RegisterIdx(base::INVALID_IDX),
                       .measure = ir::TypeIdx::invalid(),
                       .operands = args.finish()});
    InstrSeq instrs;
    instrs.push(inst_alloc0);
    instrs.push(inst_alloc1);
    instrs.push(inst);
    builder.set_block_instrs(entry, instrs.finish());
    builder.function({
        .meta = {.return_type = i32,
                 .param_types = {},
                 .name = str::EMPTY_STRING_ID,
                 .path = str::EMPTY_STRING_ID,
                 .kind = SymbolKind::Foreign,
                 .generics = TypeIdxRange{}},
        .blocks = {entry, 1},
    });
    check_invalid(std::move(builder).build(),
                  VerificationErrorKind::InvalidSwitch);
  }
}

TEST_CASE("Verify memory shapes") {
  // GetElementPtr without indexes reports InvalidGetElementPtr.
  {
    StorageBuilder builder;
    const TypeIdx i32 = builder.primitive(TypeTag::I32);
    const ImmutableIdx one =
        builder.immutable({.type = i32, .data = {.i32_value = 1}});
    const OperandIdx size = builder.operand(Operand::from_immutable(one, i32));
    const InstructionIdx inst_alloc =
        builder.instr({.op = Opcode::Alloca,
                       .flags = {},
                       .dst = RegisterIdx(0),
                       .measure = ir::TypeIdx::invalid(),
                       .operands = {size, 1}});
    builder.reg({.type = i32, .def_idx = inst_alloc});
    const BlockIdx entry = builder.block({{}, {}});
    OperandSeq args;
    args.push(builder.operand(Operand::from_register(RegisterIdx(0), i32)));
    const InstructionIdx inst =
        builder.instr({.op = Opcode::GetElementPtr,
                       .flags = {},
                       .dst = RegisterIdx(base::INVALID_IDX),
                       .measure = ir::TypeIdx::invalid(),
                       .operands = args.finish()});
    const OperandIdx gep_ret_arg =
        builder.operand(Operand::from_immutable(one, i32));
    const InstructionIdx inst_gep_ret =
        builder.instr({.op = Opcode::Ret,
                       .flags = {},
                       .dst = RegisterIdx(base::INVALID_IDX),
                       .measure = ir::TypeIdx::invalid(),
                       .operands = {gep_ret_arg, 1}});
    InstrSeq instrs;
    instrs.push(inst_alloc);
    instrs.push(inst);
    instrs.push(inst_gep_ret);
    builder.set_block_instrs(entry, instrs.finish());
    builder.function({
        .meta = {.return_type = i32,
                 .param_types = {},
                 .name = str::EMPTY_STRING_ID,
                 .path = str::EMPTY_STRING_ID,
                 .kind = SymbolKind::Foreign,
                 .generics = TypeIdxRange{}},
        .blocks = {entry, 1},
    });
    check_invalid(std::move(builder).build(),
                  VerificationErrorKind::InvalidGetElementPtr);
  }
  // ExtractValue without indexes reports InvalidExtractInsert.
  {
    StorageBuilder builder;
    const TypeIdx i32 = builder.primitive(TypeTag::I32);
    const ImmutableIdx one =
        builder.immutable({.type = i32, .data = {.i32_value = 1}});
    const OperandIdx size = builder.operand(Operand::from_immutable(one, i32));
    const InstructionIdx inst_alloc =
        builder.instr({.op = Opcode::Alloca,
                       .flags = {},
                       .dst = RegisterIdx(0),
                       .measure = ir::TypeIdx::invalid(),
                       .operands = {size, 1}});
    builder.reg({.type = i32, .def_idx = inst_alloc});
    const BlockIdx entry = builder.block({{}, {}});
    OperandSeq args;
    args.push(builder.operand(Operand::from_register(RegisterIdx(0), i32)));
    const InstructionIdx inst =
        builder.instr({.op = Opcode::ExtractValue,
                       .flags = {},
                       .dst = RegisterIdx(1),
                       .measure = ir::TypeIdx::invalid(),
                       .operands = args.finish()});
    builder.reg({.type = i32, .def_idx = inst});
    const OperandIdx ext_ret_arg =
        builder.operand(Operand::from_immutable(one, i32));
    const InstructionIdx inst_ext_ret =
        builder.instr({.op = Opcode::Ret,
                       .flags = {},
                       .dst = RegisterIdx(base::INVALID_IDX),
                       .measure = ir::TypeIdx::invalid(),
                       .operands = {ext_ret_arg, 1}});
    InstrSeq instrs;
    instrs.push(inst_alloc);
    instrs.push(inst);
    instrs.push(inst_ext_ret);
    builder.set_block_instrs(entry, instrs.finish());
    builder.function({
        .meta = {.return_type = i32,
                 .param_types = {},
                 .name = str::EMPTY_STRING_ID,
                 .path = str::EMPTY_STRING_ID,
                 .kind = SymbolKind::Foreign,
                 .generics = TypeIdxRange{}},
        .blocks = {entry, 1},
    });
    check_invalid(std::move(builder).build(),
                  VerificationErrorKind::InvalidExtractInsert);
  }
}

TEST_CASE("Verify call arity") {
  StorageBuilder builder;
  const TypeIdx i32 = builder.primitive(TypeTag::I32);
  const TypeIdx p0 = builder.ref_type(i32);
  const ExternalFunctionIdx callee =
      builder.external_function({.meta = {.return_type = i32,
                                          .param_types = {p0, 1},
                                          .name = str::EMPTY_STRING_ID,
                                          .path = str::EMPTY_STRING_ID,
                                          .kind = SymbolKind::Foreign,
                                          .generics = TypeIdxRange{}},
                                 .calling_conv = CallingConvention::C});
  const OperandIdx head = builder.operand(Operand::from_external_function(
      callee, primitive_idx(TypeTag::Function)));
  const InstructionIdx inst =
      builder.instr({.op = Opcode::Call,
                     .flags = {},
                     .dst = RegisterIdx(base::INVALID_IDX),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = {head, 1}});
  const ImmutableIdx zero =
      builder.immutable({.type = i32, .data = {.i32_value = 0}});
  const OperandIdx ret_arg =
      builder.operand(Operand::from_immutable(zero, i32));
  const InstructionIdx inst_ret =
      builder.instr({.op = Opcode::Ret,
                     .flags = {},
                     .dst = RegisterIdx(base::INVALID_IDX),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = {ret_arg, 1}});
  const BlockIdx entry = builder.block({{}, {}});
  InstrSeq instrs;
  instrs.push(inst);
  instrs.push(inst_ret);
  builder.set_block_instrs(entry, instrs.finish());
  builder.function({
      .meta = {.return_type = i32,
               .param_types = {},
               .name = str::EMPTY_STRING_ID,
               .path = str::EMPTY_STRING_ID,
               .kind = SymbolKind::Foreign,
               .generics = TypeIdxRange{}},
      .blocks = {entry, 1},
  });
  // One declared parameter but zero call arguments.
  check_invalid(std::move(builder).build(),
                VerificationErrorKind::InvalidCallee);
}

TEST_CASE("VerificationError converts to diagnostic") {
  const VerificationError error{
      .kind = VerificationErrorKind::UndefinedRegister, .index = 5};
  const diag::Diagnostic diag = error.to_diagnostic();
  CHECK(diag.severity == diag::Severity::Error);
  CHECK(diag.code.has_value());
  if (!diag.code.has_value()) {
    return;
  }
  CHECK(diag.code->stage == diag::Stage::Ir);
  // Ids start at 1, so the first kind is 1 and none is ever 0.
  CHECK(diag.code->id >= 1);
  CHECK(diag.message == "UndefinedRegister");
  CHECK(!diag.has_primary_span);

  // Codes are stable per kind.
  const VerificationError other{
      .kind = VerificationErrorKind::UnterminatedBlock, .index = 0};
  const diag::Diagnostic other_diag = other.to_diagnostic();
  CHECK(other_diag.code.has_value());
  if (!other_diag.code.has_value()) {
    return;
  }
  CHECK(other_diag.code->id != diag.code->id);
}

// A branch fills the target's parameters positionally, so its operand
// count is one target plus one value per parameter.
TEST_CASE("Verify Br argument count") {
  StorageBuilder builder;
  const TypeIdx i32 = builder.primitive(TypeTag::I32);
  builder.reg({.type = i32, .def_idx = InstructionIdx(base::INVALID_IDX)});
  const BlockParamIdx param =
      builder.block_param({.type = i32, .reg = RegisterIdx(0)});

  const BlockIdx entry = builder.block({{}, {}});
  const BlockIdx target = builder.block({{}, {}});
  BlockParamSeq target_params;
  target_params.push(param);
  builder.set_block_params(target, target_params.finish());

  const InstructionIdx ret =
      builder.instr({.op = Opcode::Ret,
                     .flags = {},
                     .dst = RegisterIdx(base::INVALID_IDX),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = {}});
  InstrSeq target_instrs;
  target_instrs.push(ret);
  builder.set_block_instrs(target, target_instrs.finish());

  // The target takes one parameter, but the Br names no argument.
  OperandSeq args;
  args.push(builder.operand(Operand::from_block(target, i32)));
  const InstructionIdx br =
      builder.instr({.op = Opcode::Br,
                     .flags = {},
                     .dst = RegisterIdx(base::INVALID_IDX),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = args.finish()});
  InstrSeq instrs;
  instrs.push(br);
  builder.set_block_instrs(entry, instrs.finish());

  BlockSeq blocks;
  blocks.push(entry);
  blocks.push(target);
  builder.function({
      .meta = void_meta(),
      .blocks = blocks.finish(),
  });
  check_invalid(std::move(builder).build(),
                VerificationErrorKind::InvalidBranchTarget);
}

// A type query names the measured type, so a stray index is a shape
// error rather than an out-of-bounds read in the emitter.
TEST_CASE("Verify a type query's measured index") {
  StorageBuilder builder;
  const TypeIdx i32 = builder.primitive(TypeTag::I32);
  const InstructionIdx query = builder.instr({.op = Opcode::TypeSizeOf,
                                              .flags = {},
                                              .dst = RegisterIdx(0),
                                              .measure = TypeIdx(99999),
                                              .operands = {}});
  builder.reg({.type = i32, .def_idx = query});
  const InstructionIdx ret =
      builder.instr({.op = Opcode::Ret,
                     .flags = {},
                     .dst = RegisterIdx(base::INVALID_IDX),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = {}});
  InstrSeq instrs;
  instrs.push(query);
  instrs.push(ret);
  const BlockIdx block = builder.block({
      .instrs = instrs.finish(),
      .block_params = {},
  });
  builder.function({
      .meta = void_meta(),
      .blocks = {block, 1},
  });
  check_invalid(std::move(builder).build(),
                VerificationErrorKind::InvalidTypeQuery);
}

// Instantiation arguments feed the mangler and the consumers that walk
// a nominal's parameters, so a range that leaves the type table is a
// shape error rather than a read into whatever follows.
TEST_CASE("Verify struct and enum generic arguments") {
  {
    StorageBuilder builder;
    const TypeIdx i32 = builder.primitive(TypeTag::I32);
    TypeSeq fields;
    fields.push(builder.ref_type(i32));
    (void)builder.struct_type(str::EMPTY_STRING_ID, fields.finish(),
                              TypeIdxRange{TypeIdx(99999), 1});
    check_invalid(std::move(builder).build(),
                  VerificationErrorKind::StructParamsOutOfRange);
  }
  {
    StorageBuilder builder;
    const EnumVariantTypeIdx variant =
        builder.enum_variant(str::EMPTY_STRING_ID, TypeIdxRange{});
    (void)builder.enum_type(str::EMPTY_STRING_ID, {variant, 1},
                            TypeIdxRange{TypeIdx(99999), 1});
    check_invalid(std::move(builder).build(),
                  VerificationErrorKind::EnumParamsOutOfRange);
  }
}

TEST_CASE("Verify function instantiation arguments") {
  StorageBuilder builder;
  const InstructionIdx ret =
      builder.instr({.op = Opcode::Ret,
                     .flags = {},
                     .dst = RegisterIdx(base::INVALID_IDX),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = {}});
  const BlockIdx block = builder.block({
      .instrs = {ret, 1},
      .block_params = {},
  });
  builder.function({
      .meta = {.return_type = primitive_idx(TypeTag::Void),
               .param_types = {},
               .name = str::EMPTY_STRING_ID,
               .path = str::EMPTY_STRING_ID,
               .kind = SymbolKind::Free,
               .generics = TypeIdxRange{TypeIdx(99999), 1}},
      .blocks = {block, 1},
  });
  check_invalid(std::move(builder).build(),
                VerificationErrorKind::FunctionGenericsOutOfRange);
}

TEST_CASE("Verify a parametric callee's function") {
  // A Generic row names the parametric function its call clones; a row
  // whose index leaves the table could not be resolved.
  StorageBuilder builder;
  (void)builder.parametric_callee({.kind = ParametricCalleeKind::Generic,
                                   .function = FunctionIdx(99999),
                                   .spec = str::INVALID_STRING_POOL_ID,
                                   .method = str::INVALID_STRING_POOL_ID,
                                   .args = {}});
  check_invalid(std::move(builder).build(),
                VerificationErrorKind::ParametricCalleeOutOfRange);
}

TEST_CASE("Verify a parametric callee's arguments") {
  // The row's arguments index the type table, and the specialization
  // substitutes them one by one.
  StorageBuilder builder;
  (void)builder.parametric_callee({.kind = ParametricCalleeKind::Dispatch,
                                   .function = FunctionIdx(base::INVALID_IDX),
                                   .spec = str::EMPTY_STRING_ID,
                                   .method = str::EMPTY_STRING_ID,
                                   .args = {TypeIdx(99999), 1}});
  check_invalid(std::move(builder).build(),
                VerificationErrorKind::ParametricCalleeArgsOutOfRange);
}

TEST_CASE("Verify the parametric function list") {
  // The borrow pass and the backends skip every listed function by its
  // index, so one that leaves the table skips nothing.
  StorageBuilder builder;
  builder.add_parametric_function(FunctionIdx(99999));
  check_invalid(std::move(builder).build(),
                VerificationErrorKind::ParametricFunctionOutOfRange);
}

TEST_CASE("Verify a parametric end outside a parametric body") {
  // Only the specialization pass rewrites a ParametricDrop, and it
  // walks the listed bodies: one in a body it already resolved would
  // reach a backend as an opcode it does not know.
  const auto build = [](bool parametric) {
    StorageBuilder builder;
    InstrSeq instrs;
    const RegisterIdx value(0);
    const OperandIdx place = builder.operand(
        Operand::from_register(value, primitive_idx(TypeTag::I32)));
    const InstructionIdx drop = builder.instr({
        .op = Opcode::ParametricDrop,
        .flags = {},
        .dst = RegisterIdx::invalid(),
        .measure = primitive_idx(TypeTag::I32),
        .operands = {place, 1},
    });
    instrs.push(drop);
    const InstructionIdx ret = builder.instr({
        .op = Opcode::Ret,
        .flags = {},
        .dst = RegisterIdx::invalid(),
        .measure = TypeIdx::invalid(),
        .operands = {},
    });
    instrs.push(ret);
    const BlockParamIdx param = builder.block_param(
        {.type = primitive_idx(TypeTag::I32), .reg = value});
    builder.reg({.type = primitive_idx(TypeTag::I32),
                 .def_idx = InstructionIdx::invalid()});
    const BlockIdx block =
        builder.block({.instrs = instrs.finish(), .block_params = {param, 1}});
    builder.function({.meta = void_meta(), .blocks = {block, 1}});
    if (parametric) {
      builder.add_parametric_function(FunctionIdx(0));
    }
    return std::move(builder).build();
  };
  check_invalid(build(false), VerificationErrorKind::MisplacedParametricDrop);
  CHECK(build(true).is_ok());
}

TEST_CASE("Verify a semantic marker never stays in a published body") {
  const auto build = [](bool parametric) {
    StorageBuilder builder;
    InstrSeq instrs;
    const RegisterIdx value(0);
    const OperandIdx place = builder.operand(
        Operand::from_register(value, primitive_idx(TypeTag::I32)));
    const InstructionIdx comp = builder.instr({
        .op = Opcode::CompValue,
        .flags = {},
        .dst = value,
        .measure = primitive_idx(TypeTag::I32),
        .operands = {place, 1},
    });
    instrs.push(comp);
    const InstructionIdx ret = builder.instr({
        .op = Opcode::Ret,
        .flags = {},
        .dst = RegisterIdx::invalid(),
        .measure = TypeIdx::invalid(),
        .operands = {},
    });
    instrs.push(ret);
    builder.reg({.type = primitive_idx(TypeTag::I32), .def_idx = comp});
    const BlockIdx block =
        builder.block({.instrs = instrs.finish(), .block_params = {}});
    builder.function({.meta = void_meta(), .blocks = {block, 1}});
    if (parametric) {
      builder.add_parametric_function(FunctionIdx(0));
    }
    return std::move(builder).build();
  };
  check_invalid(build(false), VerificationErrorKind::MisplacedSemanticMarker);
  check_invalid(build(true), VerificationErrorKind::MisplacedSemanticMarker);
}

TEST_CASE("Verify an unresolved callee outside a parametric body") {
  // The specialization pass rewrites a callee record into the function
  // its arguments instantiate; a record left in a body it resolved
  // would reach a backend as an operand it cannot name.
  const auto build = [](bool parametric) {
    StorageBuilder builder;
    InstrSeq instrs;
    const TypeIdx void_ty = builder.primitive(TypeTag::Void);
    const ParametricCalleeIdx callee = builder.parametric_callee({
        .kind = ParametricCalleeKind::Generic,
        .function = FunctionIdx(0),
        .spec = str::INVALID_STRING_POOL_ID,
        .method = str::INVALID_STRING_POOL_ID,
        .args = {},
    });
    const TypeIdx callee_ty = builder.func_type(TypeIdxRange{}, void_ty);
    const OperandIdx head =
        builder.operand(Operand::from_parametric_callee(callee, callee_ty));
    const InstructionIdx call = builder.instr({
        .op = Opcode::Call,
        .flags = {},
        .dst = RegisterIdx::invalid(),
        .measure = TypeIdx::invalid(),
        .operands = {head, 1},
    });
    instrs.push(call);
    const InstructionIdx ret = builder.instr({
        .op = Opcode::Ret,
        .flags = {},
        .dst = RegisterIdx::invalid(),
        .measure = TypeIdx::invalid(),
        .operands = {},
    });
    instrs.push(ret);
    const BlockIdx block =
        builder.block({.instrs = instrs.finish(), .block_params = {}});
    builder.function({.meta = void_meta(), .blocks = {block, 1}});
    if (parametric) {
      builder.add_parametric_function(FunctionIdx(0));
    }
    return std::move(builder).build();
  };
  check_invalid(build(false), VerificationErrorKind::MisplacedParametricCall);
  CHECK(build(true).is_ok());
}

TEST_CASE("Verify a type parameter outside a parametric body") {
  // A resolved body names no parameter: every type a clone holds was
  // substituted, and a parameter has no layout any reader could answer
  const auto build = [](bool parametric) {
    StorageBuilder builder;
    InstrSeq instrs;
    const TypeIdx param = builder.param_type(0);
    const RegisterIdx value(0);
    builder.reg({.type = param, .def_idx = InstructionIdx::invalid()});
    const BlockParamIdx bound =
        builder.block_param({.type = param, .reg = value});
    const InstructionIdx ret = builder.instr({
        .op = Opcode::Ret,
        .flags = {},
        .dst = RegisterIdx::invalid(),
        .measure = TypeIdx::invalid(),
        .operands = {},
    });
    instrs.push(ret);
    const BlockIdx block =
        builder.block({.instrs = instrs.finish(), .block_params = {bound, 1}});
    builder.function({.meta = void_meta(), .blocks = {block, 1}});
    if (parametric) {
      builder.add_parametric_function(FunctionIdx(0));
    }
    return std::move(builder).build();
  };
  check_invalid(build(false), VerificationErrorKind::MisplacedParametricType);
  CHECK(build(true).is_ok());
}

TEST_CASE("Verify a parameter inside a composite outside a parametric body") {
  // The refusal reads a type's parts: a tuple holding a parameter names
  // one just as a bare parameter does, whether the body carries it in a
  // signature or in a block.
  const auto build = [](bool parametric) {
    StorageBuilder builder;
    TypeSeq elements;
    elements.push(builder.param_type(0));
    elements.push(builder.ref_type(builder.primitive(TypeTag::I32)));
    const TypeIdx tuple = builder.tuple_type(elements.finish());
    const RegisterIdx value(0);
    builder.reg({.type = tuple, .def_idx = InstructionIdx::invalid()});
    const BlockParamIdx bound =
        builder.block_param({.type = tuple, .reg = value});
    const InstructionIdx ret = builder.instr({
        .op = Opcode::Ret,
        .flags = {},
        .dst = RegisterIdx::invalid(),
        .measure = TypeIdx::invalid(),
        .operands = {},
    });
    InstrSeq instrs;
    instrs.push(ret);
    const BlockIdx block =
        builder.block({.instrs = instrs.finish(), .block_params = {bound, 1}});
    FunctionMeta meta = void_meta();
    TypeSeq params;
    params.push(tuple);
    meta.param_types = params.finish();
    builder.function({.meta = meta, .blocks = {block, 1}});
    if (parametric) {
      builder.add_parametric_function(FunctionIdx(0));
    }
    return std::move(builder).build();
  };
  check_invalid(build(false), VerificationErrorKind::MisplacedParametricType);
  CHECK(build(true).is_ok());
}

TEST_CASE("Verify external function metadata") {
  // `build_external` produces an otherwise valid package whose one
  // external carries the metadata under test; consumers dereference
  // every field, so each has to be checked where it enters.
  const auto build_external = [](ExternalFunction external) {
    StorageBuilder builder;
    builder.external_function(external);
    const InstructionIdx ret =
        builder.instr({.op = Opcode::Ret,
                       .flags = {},
                       .dst = RegisterIdx(base::INVALID_IDX),
                       .measure = ir::TypeIdx::invalid(),
                       .operands = {}});
    const BlockIdx block = builder.block({
        .instrs = {ret, 1},
        .block_params = {},
    });
    builder.function({
        .meta = void_meta(),
        .blocks = {block, 1},
    });
    return std::move(builder).build();
  };
  const auto external = [](FunctionMeta meta) {
    return ExternalFunction{.meta = meta, .calling_conv = CallingConvention::C};
  };
  const FunctionMeta good{
      .return_type = primitive_idx(TypeTag::Void),
      .param_types = {},
      .name = str::EMPTY_STRING_ID,
      .path = str::EMPTY_STRING_ID,
      .kind = SymbolKind::Foreign,
      .generics = TypeIdxRange{},
  };

  check_invalid(build_external(external(FunctionMeta{
                    .return_type = TypeIdx(99999),
                    .param_types = {},
                    .name = str::EMPTY_STRING_ID,
                    .path = str::EMPTY_STRING_ID,
                    .kind = SymbolKind::Foreign,
                    .generics = TypeIdxRange{},
                })),
                VerificationErrorKind::TypeIdxOutOfRange);
  check_invalid(build_external(external(FunctionMeta{
                    .return_type = primitive_idx(TypeTag::Void),
                    .param_types = TypeIdxRange{TypeIdx(99999), 1},
                    .name = str::EMPTY_STRING_ID,
                    .path = str::EMPTY_STRING_ID,
                    .kind = SymbolKind::Foreign,
                    .generics = TypeIdxRange{},
                })),
                VerificationErrorKind::FunctionParamTypesOutOfRange);
  check_invalid(build_external(external(FunctionMeta{
                    .return_type = primitive_idx(TypeTag::Void),
                    .param_types = {},
                    .name = str::EMPTY_STRING_ID,
                    .path = str::EMPTY_STRING_ID,
                    .kind = SymbolKind::Foreign,
                    .generics = TypeIdxRange{TypeIdx(99999), 1},
                })),
                VerificationErrorKind::FunctionGenericsOutOfRange);
  check_invalid(build_external(external(FunctionMeta{
                    .return_type = primitive_idx(TypeTag::Void),
                    .param_types = {},
                    .name = str::EMPTY_STRING_ID,
                    .path = str::EMPTY_STRING_ID,
                    .kind = static_cast<SymbolKind>(9),
                    .generics = TypeIdxRange{},
                })),
                VerificationErrorKind::InvalidSymbolKind);
  check_invalid(build_external(ExternalFunction{
                    .meta = good,
                    .calling_conv = static_cast<CallingConvention>(3),
                }),
                VerificationErrorKind::InvalidCallingConvention);
}

// Every consumer indexes an instruction's operands by position, so an
// operand count the opcode cannot carry, or an opcode no enumerator
// defines, must not pass the verifier.
TEST_CASE("Verify instruction operand arity") {
  // `append_ret` adds the block's terminator after `bad`; a terminator
  // under test is its own last instruction and passes false.
  const auto build_with = [](Instruction bad, bool append_ret) {
    StorageBuilder builder;
    const ImmutableIdx one = builder.immutable(
        {.type = primitive_idx(TypeTag::I32), .data = {.i32_value = 1}});
    (void)builder.operand(
        Operand::from_immutable(one, primitive_idx(TypeTag::I32)));
    (void)builder.operand(
        Operand::from_immutable(one, primitive_idx(TypeTag::I32)));
    builder.reg({.type = primitive_idx(TypeTag::I1),
                 .def_idx = InstructionIdx(base::INVALID_IDX)});
    const InstructionIdx bad_at = builder.instr(bad);
    InstructionIdx last = bad_at;
    if (append_ret) {
      last = builder.instr({.op = Opcode::Ret,
                            .flags = {},
                            .dst = RegisterIdx(base::INVALID_IDX),
                            .measure = ir::TypeIdx::invalid(),
                            .operands = {}});
    }
    const BlockIdx block = builder.block({
        .instrs = {bad_at, last.idx - bad_at.idx + 1},
        .block_params = {},
    });
    builder.function({
        .meta = void_meta(),
        .blocks = {block, 1},
    });
    return std::move(builder).build();
  };

  // `Not` takes exactly one operand; zero and two are both shapes no
  // emitter accepts.
  check_invalid(build_with({.op = Opcode::Not,
                            .flags = {},
                            .dst = RegisterIdx(0),
                            .measure = ir::TypeIdx::invalid(),
                            .operands = {}},
                           /*append_ret=*/true),
                VerificationErrorKind::InstrOperandArity);
  check_invalid(build_with({.op = Opcode::Not,
                            .flags = {},
                            .dst = RegisterIdx(0),
                            .measure = ir::TypeIdx::invalid(),
                            .operands = {OperandIdx(0), 2}},
                           /*append_ret=*/true),
                VerificationErrorKind::InstrOperandArity);
  // A `Ret` carries at most the returned value; it is the terminator, so
  // it stands alone.
  check_invalid(build_with({.op = Opcode::Ret,
                            .flags = {},
                            .dst = RegisterIdx(base::INVALID_IDX),
                            .measure = ir::TypeIdx::invalid(),
                            .operands = {OperandIdx(0), 2}},
                           /*append_ret=*/false),
                VerificationErrorKind::InstrOperandArity);
  // No enumerator has this value; a reader can still produce it.
  check_invalid(build_with({.op = static_cast<Opcode>(0xFE),
                            .flags = {},
                            .dst = RegisterIdx(base::INVALID_IDX),
                            .measure = ir::TypeIdx::invalid(),
                            .operands = {}},
                           /*append_ret=*/true),
                VerificationErrorKind::UnknownOpcode);
}

TEST_CASE("Every verification kind maps to its own stable diagnostic code") {
  constexpr u8 LAST =
      static_cast<u8>(VerificationErrorKind::MisplacedSemanticMarker);
  for (u8 raw = 0; raw <= LAST; ++raw) {
    const auto kind = static_cast<VerificationErrorKind>(raw);
    const diag::Diagnostic diagnostic =
        VerificationError{kind, 0}.to_diagnostic();
    CHECK(diagnostic.severity == diag::Severity::Error);
    CHECK(diagnostic.code.has_value());
    if (!diagnostic.code.has_value()) {
      continue;
    }
    CHECK(diagnostic.code->stage == diag::Stage::Ir);
    CHECK(diagnostic.code->id == raw + 1);
    CHECK(diagnostic.message == format_as(kind));
    CHECK(!diagnostic.message.empty());
  }
}

}  // namespace ir
