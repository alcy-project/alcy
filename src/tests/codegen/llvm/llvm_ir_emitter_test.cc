// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "codegen/llvm/llvm_ir_emitter.h"

#include <array>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "codegen/llvm/common.h"
#include "codegen/llvm/llvm_backend.h"
#include "codegen/llvm/target.h"
#include "diag/span.h"
#include "doctest/doctest.h"
#include "fpag/base/idx.h"
#include "fpag/mem/page_allocator.h"
#include "fpag/str/string_pool_id.h"
#include "ir/common.h"
#include "ir/function.h"
#include "ir/instruction_flags.h"
#include "ir/opcode.h"
#include "ir/seq_builder.h"
#include "ir/storage.h"
#include "ir/storage_builder.h"
#include "ir/symbol_table.h"
#include "ir/type.h"
#include "overlay/overlay.h"
#include "symbol/mangle.h"

namespace codegen::llvm {

namespace {

// The host machine, which is what a test emits for. The pipeline builds
// this once per run; a test that calls the emitter directly configures the
// module itself, because the emitter reads the data layout.
Target host_target() {
  return Target{host_triple(), ir::PointerWidth::W64};
}

// `main() -> i32 { ret 1 + 1 }` with the source add, so a checked and
// an unchecked emission of the same module can be compared.
ir::VerifiedStorage add_one_ir(ir::SymbolTable* interner) {
  ir::StorageBuilder builder;
  const ir::TypeIdx i32 = ir::primitive_idx(ir::TypeTag::I32);
  const ir::ImmutableIdx one =
      builder.immutable({.type = i32, .data = {.i32_value = 1}});
  ir::OperandSeq add_args;
  add_args.push(builder.operand(ir::Operand::from_immutable(one, i32)));
  add_args.push(builder.operand(ir::Operand::from_immutable(one, i32)));
  const ir::InstructionIdx inst_add =
      builder.instr({.op = ir::Opcode::IntAdd,
                     .flags = {},
                     .dst = ir::RegisterIdx(0),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = add_args.finish()});
  builder.reg({.type = i32, .def_idx = inst_add});
  const ir::OperandIdx reg_op =
      builder.operand(ir::Operand::from_register(ir::RegisterIdx(0), i32));
  const ir::InstructionIdx inst_ret =
      builder.instr({.op = ir::Opcode::Ret,
                     .flags = {},
                     .dst = ir::RegisterIdx(base::INVALID_IDX),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = {reg_op, 1}});
  ir::InstrSeq instrs;
  instrs.push(inst_add);
  instrs.push(inst_ret);
  const ir::BlockIdx block =
      builder.block({.instrs = instrs.finish(), .block_params = {}});
  builder.function({.meta = {.return_type = i32,
                             .param_types = {},
                             .name = interner->intern("main"),
                             .path = str::EMPTY_STRING_ID,
                             .kind = ir::SymbolKind::Free,
                             .generics = ir::TypeIdxRange{}},
                    .blocks = {block, 1}});
  return std::move(builder).build().unwrap();
}

}  // namespace

ir::VerifiedStorage hello_world_ir(ir::SymbolTable* interner) {
  ir::StorageBuilder builder;

  const str::StringPoolId main_str = interner->intern("main");
  const str::StringPoolId puts_str = interner->intern("puts");
  const str::StringPoolId hello_str = interner->intern("Hello, World!");

  const ir::ImmutableIdx imm_1 = builder.immutable(
      {.type = ir::primitive_idx(ir::TypeTag::I32), .data = {.i32_value = 1}});

  const ir::ImmutableIdx imm_hello =
      builder.immutable({.type = ir::primitive_idx(ir::TypeTag::Str),
                         .data = {.str_id_value = hello_str}});

  const ir::TypeIdx puts_param_type_id = builder.primitive(ir::TypeTag::Ptr);
  const ir::ExternalFunctionIdx func_puts = builder.external_function({
      .meta = {.return_type = ir::primitive_idx(ir::TypeTag::I32),
               .param_types = {puts_param_type_id, 1},
               .name = puts_str,
               .path = str::EMPTY_STRING_ID,
               .kind = ir::SymbolKind::Foreign,
               .generics = ir::TypeIdxRange{}},
      .calling_conv = ir::CallingConvention::C,
  });

  // reg 0 := 1 - 1 = 0
  ir::OperandSeq sub_args;
  sub_args.push(builder.operand(
      ir::Operand::from_immutable(imm_1, ir::primitive_idx(ir::TypeTag::I32))));
  sub_args.push(builder.operand(
      ir::Operand::from_immutable(imm_1, ir::primitive_idx(ir::TypeTag::I32))));
  const ir::InstructionIdx inst_sub = builder.instr({
      .op = ir::Opcode::IntSub,
      .flags = {},
      .dst = ir::RegisterIdx(0),
      .measure = ir::TypeIdx::invalid(),
      .operands = sub_args.finish(),
  });
  builder.reg(
      {.type = ir::primitive_idx(ir::TypeTag::I32), .def_idx = inst_sub});

  // Fat strings cross as structs; extract the byte pointer first.
  const ir::ImmutableIdx imm_zero = builder.immutable(
      {.type = ir::primitive_idx(ir::TypeTag::I32), .data = {.i32_value = 0}});
  ir::OperandSeq extract_args;
  extract_args.push(builder.operand(ir::Operand::from_immutable(
      imm_hello, ir::primitive_idx(ir::TypeTag::Str))));
  extract_args.push(builder.operand(ir::Operand::from_immutable(
      imm_zero, ir::primitive_idx(ir::TypeTag::I32))));
  const ir::InstructionIdx inst_extract = builder.instr({
      .op = ir::Opcode::ExtractValue,
      .flags = {},
      .dst = ir::RegisterIdx(1),
      .measure = ir::TypeIdx::invalid(),
      .operands = extract_args.finish(),
  });
  builder.reg(
      {.type = ir::primitive_idx(ir::TypeTag::Ptr), .def_idx = inst_extract});

  const ir::RegisterIdx ret_register(2);
  ir::OperandSeq call_args;
  call_args.push(builder.operand(ir::Operand::from_external_function(
      func_puts, ir::primitive_idx(ir::TypeTag::Function))));
  call_args.push(builder.operand(ir::Operand::from_register(
      ir::RegisterIdx(1), ir::primitive_idx(ir::TypeTag::Ptr))));
  const ir::InstructionIdx inst_call = builder.instr({
      .op = ir::Opcode::Call,
      .flags = {},
      .dst = ret_register,
      .measure = ir::TypeIdx::invalid(),
      .operands = call_args.finish(),
  });
  builder.reg(
      {.type = ir::primitive_idx(ir::TypeTag::I32), .def_idx = inst_call});

  const ir::OperandIdx reg_op = builder.operand(ir::Operand::from_register(
      ret_register, ir::primitive_idx(ir::TypeTag::I32)));
  const ir::InstructionIdx inst_ret = builder.instr({
      .op = ir::Opcode::Ret,
      .flags = {},
      .dst = ir::RegisterIdx(base::INVALID_IDX),
      .measure = ir::TypeIdx::invalid(),
      .operands = {reg_op, 1},
  });

  ir::InstrSeq instrs;
  instrs.push(inst_sub);
  instrs.push(inst_extract);
  instrs.push(inst_call);
  instrs.push(inst_ret);
  const ir::BlockIdx block = builder.block({
      .instrs = instrs.finish(),
      .block_params = {},
  });

  builder.function({
      .meta = {.return_type = ir::primitive_idx(ir::TypeTag::I32),
               .param_types = {},
               .name = main_str,
               .path = str::EMPTY_STRING_ID,
               .kind = ir::SymbolKind::Foreign,
               .generics = ir::TypeIdxRange{}},
      .blocks = {block, 1},
  });

  return std::move(builder).build().unwrap();
}

TEST_CASE("Emit Hello World") {
  ::llvm::LLVMContext context;
  std::unique_ptr<::llvm::Module> module =
      std::make_unique<::llvm::Module>("llvm_ir_emitter_test", context);
  CHECK(codegen::llvm::configure_target(*module, host_target()).is_ok());

  ir::SymbolTable interner(mem::page_size());
  ir::VerifiedStorage storage = hello_world_ir(&interner);
  LlvmIrEmitter emitter(module.get(), std::move(storage), &interner,
                        host_target(), true);

  std::move(emitter).emit();

  CHECK(!::llvm::verifyModule(*module));

  std::string ir_str;
  ::llvm::raw_string_ostream os(ir_str);
  module->print(os, nullptr);
}

TEST_CASE("Reference parameters carry the ownership attributes") {
  ::llvm::LLVMContext context;
  std::unique_ptr<::llvm::Module> module = std::make_unique<::llvm::Module>(
      "llvm_ir_emitter_ref_attrs_test", context);
  CHECK(codegen::llvm::configure_target(*module, host_target()).is_ok());

  ir::SymbolTable interner(mem::page_size());
  ir::StorageBuilder builder;
  const str::StringPoolId name = interner.intern("takes_refs");
  const ir::TypeIdx i32_ty = builder.primitive(ir::TypeTag::I32);
  const ir::TypeIdx shared = builder.reference_type(i32_ty, false);
  const ir::TypeIdx exclusive = builder.reference_type(i32_ty, true);
  // The parameter range below is head-and-count, so the two reference
  // types must be consecutive in the table.
  CHECK(exclusive.idx == shared.idx + 1);

  ir::InstrSeq instrs;
  instrs.push(builder.instr({.op = ir::Opcode::Ret,
                             .flags = {},
                             .dst = ir::RegisterIdx(base::INVALID_IDX),
                             .measure = ir::TypeIdx::invalid(),
                             .operands = {}}));
  const ir::BlockIdx block =
      builder.block({.instrs = instrs.finish(), .block_params = {}});
  builder.function({
      .meta = {.return_type = ir::primitive_idx(ir::TypeTag::Void),
               .param_types = {shared, 2},
               .name = name,
               .path = str::EMPTY_STRING_ID,
               .kind = ir::SymbolKind::Free,
               .generics = ir::TypeIdxRange{}},
      .blocks = {block, 1},
  });

  LlvmIrEmitter emitter(module.get(), std::move(builder).build().unwrap(),
                        &interner, host_target(), true);
  std::move(emitter).emit();
  CHECK(!::llvm::verifyModule(*module));

  ::llvm::Function* emitted = nullptr;
  for (::llvm::Function& function : *module) {
    if (!function.isDeclaration()) {
      emitted = &function;
    }
  }
  CHECK(emitted != nullptr);
  if (emitted == nullptr) {
    return;
  }
  // `(shared, exclusive)` made the parameters consecutive.
  CHECK(emitted->hasParamAttribute(0, ::llvm::Attribute::ReadOnly));
  CHECK(emitted->hasParamAttribute(0, ::llvm::Attribute::NonNull));
  CHECK(emitted->hasParamAttribute(1, ::llvm::Attribute::NoAlias));
  CHECK(emitted->hasParamAttribute(1, ::llvm::Attribute::NonNull));
  CHECK(emitted->hasFnAttribute(::llvm::Attribute::NoUnwind));
}

TEST_CASE("Inbounds addresses and copy alignment reach the module") {
  ::llvm::LLVMContext context;
  std::unique_ptr<::llvm::Module> module =
      std::make_unique<::llvm::Module>("llvm_ir_emitter_flags_test", context);
  CHECK(codegen::llvm::configure_target(*module, host_target()).is_ok());

  ir::SymbolTable interner(mem::page_size());
  ir::StorageBuilder builder;
  const str::StringPoolId name = interner.intern("flagged");
  const ir::TypeIdx i32_ty = builder.primitive(ir::TypeTag::I32);
  const ir::TypeIdx u64_ty = builder.primitive(ir::TypeTag::U64);
  const ir::TypeIdx u64_ref = builder.reference_type(u64_ty, false);
  const ir::TypeIdx u64_mut = builder.reference_type(u64_ty, true);
  const ir::TypeIdx ptr_ty = builder.primitive(ir::TypeTag::Ptr);
  ir::TypeSeq fields;
  fields.push(builder.ref_type(i32_ty));
  fields.push(builder.ref_type(i32_ty));
  const ir::TypeIdx pair_ty = builder.struct_type(
      interner.intern("FlagPair"), fields.finish(), ir::TypeIdxRange{});

  const ir::ImmutableIdx zero =
      builder.immutable({.type = i32_ty, .data = {.i32_value = 0}});
  const ir::ImmutableIdx one =
      builder.immutable({.type = i32_ty, .data = {.i32_value = 1}});
  const ir::ImmutableIdx four =
      builder.immutable({.type = u64_ty, .data = {.u64_value = 4}});
  const ir::TypeIdx u8_ty = builder.primitive(ir::TypeTag::U8);
  const ir::ImmutableIdx ones =
      builder.immutable({.type = u8_ty, .data = {.u8_value = 0xFF}});
  const auto imm_op = [&](ir::ImmutableIdx imm, ir::TypeIdx type) {
    return builder.operand(ir::Operand::from_immutable(imm, type));
  };
  const auto reg_op = [&](ir::RegisterIdx reg, ir::TypeIdx type) {
    return builder.operand(ir::Operand::from_register(reg, type));
  };

  ir::InstrSeq instrs;
  const ir::InstructionIdx alloca =
      builder.instr({.op = ir::Opcode::Alloca,
                     .flags = {},
                     .dst = ir::RegisterIdx(0),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = {imm_op(one, i32_ty), 1}});
  instrs.push(alloca);
  builder.reg({.type = pair_ty, .def_idx = alloca});
  ir::OperandSeq gep_args;
  gep_args.push(reg_op(ir::RegisterIdx(0), pair_ty));
  gep_args.push(imm_op(zero, i32_ty));
  gep_args.push(imm_op(one, i32_ty));
  const ir::InstructionIdx gep =
      builder.instr({.op = ir::Opcode::GetElementPtr,
                     .flags = {.inbounds = true},
                     .dst = ir::RegisterIdx(1),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = gep_args.finish()});
  instrs.push(gep);
  builder.reg({.type = i32_ty, .def_idx = gep});
  ir::OperandSeq copy_args;
  copy_args.push(reg_op(ir::RegisterIdx(1), u64_mut));
  copy_args.push(reg_op(ir::RegisterIdx(1), u64_ref));
  copy_args.push(imm_op(four, u64_ty));
  instrs.push(builder.instr({.op = ir::Opcode::Memcopy,
                             .flags = {},
                             .dst = ir::RegisterIdx(base::INVALID_IDX),
                             .measure = ir::TypeIdx::invalid(),
                             .operands = copy_args.finish()}));
  ir::OperandSeq bare_copy_args;
  bare_copy_args.push(reg_op(ir::RegisterIdx(1), ptr_ty));
  bare_copy_args.push(reg_op(ir::RegisterIdx(1), ptr_ty));
  bare_copy_args.push(imm_op(four, u64_ty));
  instrs.push(builder.instr({.op = ir::Opcode::Memcopy,
                             .flags = {},
                             .dst = ir::RegisterIdx(base::INVALID_IDX),
                             .measure = ir::TypeIdx::invalid(),
                             .operands = bare_copy_args.finish()}));
  ir::OperandSeq fill_args;
  fill_args.push(reg_op(ir::RegisterIdx(1), i32_ty));
  fill_args.push(imm_op(ones, u8_ty));
  fill_args.push(imm_op(four, u64_ty));
  instrs.push(builder.instr({.op = ir::Opcode::Memset,
                             .flags = {},
                             .dst = ir::RegisterIdx(base::INVALID_IDX),
                             .measure = ir::TypeIdx::invalid(),
                             .operands = fill_args.finish()}));
  ir::OperandSeq ret_args;
  ret_args.push(imm_op(zero, i32_ty));
  instrs.push(builder.instr({.op = ir::Opcode::Ret,
                             .flags = {},
                             .dst = ir::RegisterIdx(base::INVALID_IDX),
                             .measure = ir::TypeIdx::invalid(),
                             .operands = ret_args.finish()}));
  const ir::BlockIdx block =
      builder.block({.instrs = instrs.finish(), .block_params = {}});
  builder.function({
      .meta = {.return_type = i32_ty,
               .param_types = {},
               .name = name,
               .path = str::EMPTY_STRING_ID,
               .kind = ir::SymbolKind::Free,
               .generics = ir::TypeIdxRange{}},
      .blocks = {block, 1},
  });

  LlvmIrEmitter emitter(module.get(), std::move(builder).build().unwrap(),
                        &interner, host_target(), true);
  std::move(emitter).emit();
  CHECK(!::llvm::verifyModule(*module));

  std::string text;
  ::llvm::raw_string_ostream out(text);
  module->print(out, nullptr);
  CHECK(text.find("getelementptr inbounds") != std::string::npos);
  // Each copy's alignment is the one its own operand promises: the
  // reference's is the pointee's, the bare pointer's byte alignment.
  const auto ref_copy = text.find("call void @llvm.memcpy");
  const auto bare_copy =
      ref_copy == std::string::npos
          ? std::string::npos
          : text.find("call void @llvm.memcpy", ref_copy + 1);
  CHECK(ref_copy != std::string::npos);
  CHECK(bare_copy != std::string::npos);
  if (ref_copy == std::string::npos || bare_copy == std::string::npos) {
    return;
  }
  CHECK(text.find("call void @llvm.memcpy", bare_copy + 1) ==
        std::string::npos);
  CHECK(text.substr(ref_copy, bare_copy - ref_copy).find("align 8") !=
        std::string::npos);
  CHECK(text.substr(bare_copy).find("align 1") != std::string::npos);
  // A fill's destination promises only what its operand does: a
  // pointer to one byte carries no alignment beyond the byte's.
  const auto fill = text.find("call void @llvm.memset");
  CHECK(fill != std::string::npos);
  if (fill != std::string::npos) {
    CHECK(text.substr(fill).find("align 1") != std::string::npos);
  }
}

TEST_CASE("Emit struct and array calls") {
  ::llvm::LLVMContext context;
  std::unique_ptr<::llvm::Module> module =
      std::make_unique<::llvm::Module>("struct_array_test", context);
  CHECK(codegen::llvm::configure_target(*module, host_target()).is_ok());

  ir::SymbolTable interner(mem::page_size());
  ir::StorageBuilder builder;

  const ir::TypeIdx i32 = builder.primitive(ir::TypeTag::I32);
  ir::TypeSeq fields;
  fields.push(builder.ref_type(i32));
  fields.push(builder.ref_type(i32));
  const ir::TypeIdx pair = builder.struct_type(
      interner.intern("Pair"), fields.finish(), ir::TypeIdxRange{});
  const ir::TypeIdx arr4 = builder.array_type(i32, 4);

  const ir::ExternalFunctionIdx func_mkpair = builder.external_function({
      .meta = {.return_type = pair,
               .param_types = {},
               .name = interner.intern("makepair"),
               .path = str::EMPTY_STRING_ID,
               .kind = ir::SymbolKind::Foreign,
               .generics = ir::TypeIdxRange{}},
      .calling_conv = ir::CallingConvention::C,
  });
  const ir::ExternalFunctionIdx func_mkarr = builder.external_function({
      .meta = {.return_type = arr4,
               .param_types = {},
               .name = interner.intern("mkarr"),
               .path = str::EMPTY_STRING_ID,
               .kind = ir::SymbolKind::Foreign,
               .generics = ir::TypeIdxRange{}},
      .calling_conv = ir::CallingConvention::C,
  });

  // @testpair() -> {i32, i32} { %r = call @makepair(); ret %r }
  const ir::OperandIdx mkpair_op =
      builder.operand(ir::Operand::from_external_function(func_mkpair, pair));
  const ir::InstructionIdx inst_call = builder.instr({
      .op = ir::Opcode::Call,
      .flags = {},
      .dst = ir::RegisterIdx(0),
      .measure = ir::TypeIdx::invalid(),
      .operands = {mkpair_op, 1},
  });
  builder.reg({.type = pair, .def_idx = inst_call});
  const ir::OperandIdx ret_op =
      builder.operand(ir::Operand::from_register(ir::RegisterIdx(0), pair));
  const ir::InstructionIdx inst_ret = builder.instr({
      .op = ir::Opcode::Ret,
      .flags = {},
      .dst = ir::RegisterIdx(base::INVALID_IDX),
      .measure = ir::TypeIdx::invalid(),
      .operands = {ret_op, 1},
  });
  ir::InstrSeq instrs;
  instrs.push(inst_call);
  instrs.push(inst_ret);
  const ir::BlockIdx block = builder.block({
      .instrs = instrs.finish(),
      .block_params = {},
  });
  builder.function({
      .meta = {.return_type = pair,
               .param_types = {},
               .name = interner.intern("testpair"),
               .path = str::EMPTY_STRING_ID,
               .kind = ir::SymbolKind::Foreign,
               .generics = ir::TypeIdxRange{}},
      .blocks = {block, 1},
  });

  // @testarr() -> [4 x i32] { %r = call @mkarr(); ret %r }
  const ir::OperandIdx mkarr_op =
      builder.operand(ir::Operand::from_external_function(func_mkarr, arr4));
  const ir::InstructionIdx inst_call2 = builder.instr({
      .op = ir::Opcode::Call,
      .flags = {},
      .dst = ir::RegisterIdx(1),
      .measure = ir::TypeIdx::invalid(),
      .operands = {mkarr_op, 1},
  });
  builder.reg({.type = arr4, .def_idx = inst_call2});
  const ir::OperandIdx ret_op2 =
      builder.operand(ir::Operand::from_register(ir::RegisterIdx(1), arr4));
  const ir::InstructionIdx inst_ret2 = builder.instr({
      .op = ir::Opcode::Ret,
      .flags = {},
      .dst = ir::RegisterIdx(base::INVALID_IDX),
      .measure = ir::TypeIdx::invalid(),
      .operands = {ret_op2, 1},
  });
  ir::InstrSeq instrs2;
  instrs2.push(inst_call2);
  instrs2.push(inst_ret2);
  const ir::BlockIdx block2 = builder.block({
      .instrs = instrs2.finish(),
      .block_params = {},
  });
  builder.function({
      .meta = {.return_type = arr4,
               .param_types = {},
               .name = interner.intern("testarr"),
               .path = str::EMPTY_STRING_ID,
               .kind = ir::SymbolKind::Foreign,
               .generics = ir::TypeIdxRange{}},
      .blocks = {block2, 1},
  });

  ir::VerifiedStorage storage = std::move(builder).build().unwrap();
  LlvmIrEmitter emitter(module.get(), std::move(storage), &interner,
                        host_target(), true);

  std::move(emitter).emit();

  CHECK(!::llvm::verifyModule(*module));

  std::string ir_str;
  ::llvm::raw_string_ostream os(ir_str);
  module->print(os, nullptr);

  CHECK(ir_str.find("{ i32, i32 }") != std::string::npos);
  CHECK(ir_str.find("[4 x i32]") != std::string::npos);
}

TEST_CASE("Emit compute instructions") {
  ::llvm::LLVMContext context;
  std::unique_ptr<::llvm::Module> module =
      std::make_unique<::llvm::Module>("compute_test", context);
  CHECK(codegen::llvm::configure_target(*module, host_target()).is_ok());

  ir::SymbolTable interner(mem::page_size());
  ir::StorageBuilder builder;

  const ir::TypeIdx i32 = builder.primitive(ir::TypeTag::I32);
  const ir::TypeIdx i1 = builder.primitive(ir::TypeTag::I1);

  // @arith(i32 %a, i32 %b) -> i32, entry block takes both as parameters.
  ir::TypeSeq params;
  params.push(builder.ref_type(i32));
  params.push(builder.ref_type(i32));

  builder.reg({.type = i32, .def_idx = ir::InstructionIdx(base::INVALID_IDX)});
  builder.reg({.type = i32, .def_idx = ir::InstructionIdx(base::INVALID_IDX)});
  ir::BlockParamSeq block_params;
  block_params.push(
      builder.block_param({.type = i32, .reg = ir::RegisterIdx(0)}));
  block_params.push(
      builder.block_param({.type = i32, .reg = ir::RegisterIdx(1)}));

  ir::InstrSeq instrs;
  // Helper appending a binary instruction; dst registers are numbered
  // sequentially (r2 and up) matching reg() calls below.
  auto binary = [&](ir::Opcode op, ir::RegisterIdx lhs, ir::RegisterIdx rhs,
                    ir::TypeIdx operand_ty, ir::RegisterIdx dst) {
    ir::OperandSeq args;
    args.push(builder.operand(ir::Operand::from_register(lhs, operand_ty)));
    args.push(builder.operand(ir::Operand::from_register(rhs, operand_ty)));
    const ir::InstructionIdx inst =
        builder.instr({.op = op,
                       .flags = {},
                       .dst = dst,
                       .measure = ir::TypeIdx::invalid(),
                       .operands = args.finish()});
    instrs.push(inst);
    return inst;
  };

  // div = a / b (signed); rem = a % b (unsigned)
  const ir::InstructionIdx inst_div =
      binary(ir::Opcode::IntDiv, ir::RegisterIdx(0), ir::RegisterIdx(1), i32,
             ir::RegisterIdx(2));
  builder.reg({.type = i32, .def_idx = inst_div});
  const ir::InstructionIdx inst_rem =
      binary(ir::Opcode::UintRem, ir::RegisterIdx(0), ir::RegisterIdx(1), i32,
             ir::RegisterIdx(3));
  builder.reg({.type = i32, .def_idx = inst_rem});
  // cmp = div < rem (signed); ext = (i32)cmp; sel = cmp ? div : rem
  const ir::InstructionIdx inst_cmp =
      binary(ir::Opcode::Lt, ir::RegisterIdx(2), ir::RegisterIdx(3), i32,
             ir::RegisterIdx(4));
  builder.reg({.type = i1, .def_idx = inst_cmp});
  const ir::OperandIdx cast_arg =
      builder.operand(ir::Operand::from_register(ir::RegisterIdx(4), i1));
  const ir::InstructionIdx inst_cast =
      builder.instr({.op = ir::Opcode::TypeCast,
                     .flags = {},
                     .dst = ir::RegisterIdx(5),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = {cast_arg, 1}});
  instrs.push(inst_cast);
  builder.reg({.type = i32, .def_idx = inst_cast});
  ir::OperandSeq sel_args;
  sel_args.push(
      builder.operand(ir::Operand::from_register(ir::RegisterIdx(4), i1)));
  sel_args.push(
      builder.operand(ir::Operand::from_register(ir::RegisterIdx(2), i32)));
  sel_args.push(
      builder.operand(ir::Operand::from_register(ir::RegisterIdx(3), i32)));
  const ir::InstructionIdx inst_sel =
      builder.instr({.op = ir::Opcode::Select,
                     .flags = {},
                     .dst = ir::RegisterIdx(6),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = sel_args.finish()});
  instrs.push(inst_sel);
  builder.reg({.type = i32, .def_idx = inst_sel});
  // add = ext + sel; not = ~add; rev = bitreverse(not); ret = move(rev)
  const ir::InstructionIdx inst_add =
      binary(ir::Opcode::IntAdd, ir::RegisterIdx(5), ir::RegisterIdx(6), i32,
             ir::RegisterIdx(7));
  builder.reg({.type = i32, .def_idx = inst_add});
  const ir::OperandIdx not_arg =
      builder.operand(ir::Operand::from_register(ir::RegisterIdx(7), i32));
  const ir::InstructionIdx inst_not =
      builder.instr({.op = ir::Opcode::Not,
                     .flags = {},
                     .dst = ir::RegisterIdx(8),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = {not_arg, 1}});
  instrs.push(inst_not);
  builder.reg({.type = i32, .def_idx = inst_not});
  const ir::OperandIdx rev_arg =
      builder.operand(ir::Operand::from_register(ir::RegisterIdx(8), i32));
  const ir::InstructionIdx inst_rev =
      builder.instr({.op = ir::Opcode::BitReverse,
                     .flags = {},
                     .dst = ir::RegisterIdx(9),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = {rev_arg, 1}});
  instrs.push(inst_rev);
  builder.reg({.type = i32, .def_idx = inst_rev});
  const ir::OperandIdx mov_arg =
      builder.operand(ir::Operand::from_register(ir::RegisterIdx(9), i32));
  const ir::InstructionIdx inst_mov =
      builder.instr({.op = ir::Opcode::Move,
                     .flags = {},
                     .dst = ir::RegisterIdx(10),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = {mov_arg, 1}});
  instrs.push(inst_mov);
  builder.reg({.type = i32, .def_idx = inst_mov});
  const ir::OperandIdx drop_arg =
      builder.operand(ir::Operand::from_register(ir::RegisterIdx(10), i32));
  const ir::InstructionIdx inst_drop =
      builder.instr({.op = ir::Opcode::Drop,
                     .flags = {},
                     .dst = ir::RegisterIdx(base::INVALID_IDX),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = {drop_arg, 1}});
  instrs.push(inst_drop);
  const ir::OperandIdx ret_arg =
      builder.operand(ir::Operand::from_register(ir::RegisterIdx(10), i32));
  const ir::InstructionIdx inst_ret =
      builder.instr({.op = ir::Opcode::Ret,
                     .flags = {},
                     .dst = ir::RegisterIdx(base::INVALID_IDX),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = {ret_arg, 1}});
  instrs.push(inst_ret);

  const ir::BlockIdx block = builder.block({
      .instrs = instrs.finish(),
      .block_params = block_params.finish(),
  });
  builder.function({
      .meta = {.return_type = i32,
               .param_types = params.finish(),
               .name = interner.intern("arith"),
               .path = str::EMPTY_STRING_ID,
               .kind = ir::SymbolKind::Foreign,
               .generics = ir::TypeIdxRange{}},
      .blocks = {block, 1},
  });

  ir::VerifiedStorage storage = std::move(builder).build().unwrap();
  LlvmIrEmitter emitter(module.get(), std::move(storage), &interner,
                        host_target(), true);

  std::move(emitter).emit();

  CHECK(!::llvm::verifyModule(*module));

  std::string ir_str;
  ::llvm::raw_string_ostream os(ir_str);
  module->print(os, nullptr);

  CHECK(ir_str.find("sdiv") != std::string::npos);
  CHECK(ir_str.find("urem") != std::string::npos);
  CHECK(ir_str.find("icmp slt") != std::string::npos);
  CHECK(ir_str.find("zext") != std::string::npos);
  CHECK(ir_str.find("select") != std::string::npos);
  CHECK(ir_str.find("bitreverse") != std::string::npos);
}

TEST_CASE("Emit control flow") {
  ::llvm::LLVMContext context;
  std::unique_ptr<::llvm::Module> module =
      std::make_unique<::llvm::Module>("control_test", context);
  CHECK(codegen::llvm::configure_target(*module, host_target()).is_ok());

  ir::SymbolTable interner(mem::page_size());
  ir::StorageBuilder builder;

  const ir::TypeIdx i32 = builder.primitive(ir::TypeTag::I32);
  const ir::TypeIdx i1 = builder.primitive(ir::TypeTag::I1);
  const ir::ImmutableIdx one =
      builder.immutable({.type = i32, .data = {.i32_value = 1}});
  const ir::ImmutableIdx zero =
      builder.immutable({.type = i32, .data = {.i32_value = 0}});
  const ir::ImmutableIdx two =
      builder.immutable({.type = i32, .data = {.i32_value = 2}});
  const ir::ImmutableIdx ten =
      builder.immutable({.type = i32, .data = {.i32_value = 10}});
  const ir::ImmutableIdx twenty =
      builder.immutable({.type = i32, .data = {.i32_value = 20}});

  // @condbr(i1 %c) -> i32 with entry/then/else blocks.
  ir::TypeSeq cond_params;
  cond_params.push(builder.ref_type(i1));
  builder.reg({.type = i1, .def_idx = ir::InstructionIdx(base::INVALID_IDX)});
  const ir::BlockParamIdx cond_param =
      builder.block_param({.type = i1, .reg = ir::RegisterIdx(0)});

  auto ret_block = [&](ir::ImmutableIdx value) {
    ir::OperandSeq args;
    args.push(builder.operand(ir::Operand::from_immutable(value, i32)));
    const ir::InstructionIdx inst =
        builder.instr({.op = ir::Opcode::Ret,
                       .flags = {},
                       .dst = ir::RegisterIdx(base::INVALID_IDX),
                       .measure = ir::TypeIdx::invalid(),
                       .operands = args.finish()});
    ir::InstrSeq instrs;
    instrs.push(inst);
    return builder.block({.instrs = instrs.finish(), .block_params = {}});
  };

  // The entry block is declared empty first (LLVM requires it first in
  // vector order) and backpatched once the targets exist.
  const ir::BlockIdx cond_entry = builder.block({{}, {}});
  const ir::BlockIdx then_block = ret_block(one);
  const ir::BlockIdx else_block = ret_block(zero);

  ir::OperandSeq cond_args;
  cond_args.push(
      builder.operand(ir::Operand::from_register(ir::RegisterIdx(0), i1)));
  cond_args.push(builder.operand(ir::Operand::from_block(then_block, i32)));
  cond_args.push(builder.operand(ir::Operand::from_block(else_block, i32)));
  const ir::InstructionIdx inst_condbr =
      builder.instr({.op = ir::Opcode::CondBr,
                     .flags = {},
                     .dst = ir::RegisterIdx(base::INVALID_IDX),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = cond_args.finish()});
  ir::InstrSeq entry_instrs;
  entry_instrs.push(inst_condbr);
  builder.set_block_instrs(cond_entry, entry_instrs.finish());
  ir::BlockParamSeq entry_params;
  entry_params.push(cond_param);
  builder.set_block_params(cond_entry, entry_params.finish());
  ir::BlockSeq cond_blocks;
  cond_blocks.push(cond_entry);
  cond_blocks.push(then_block);
  cond_blocks.push(else_block);
  builder.function({
      .meta = {.return_type = i32,
               .param_types = cond_params.finish(),
               .name = interner.intern("condbr"),
               .path = str::EMPTY_STRING_ID,
               .kind = ir::SymbolKind::Foreign,
               .generics = ir::TypeIdxRange{}},
      .blocks = cond_blocks.finish(),
  });

  // @sw(i32 %v) -> i32 with entry/default/case blocks.
  builder.reg({.type = i32, .def_idx = ir::InstructionIdx(base::INVALID_IDX)});
  const ir::BlockIdx sw_entry = builder.block({{}, {}});
  const ir::BlockIdx sw_default = ret_block(zero);
  const ir::BlockIdx sw_case1 = ret_block(ten);
  const ir::BlockIdx sw_case2 = ret_block(twenty);
  ir::OperandSeq sw_args;
  sw_args.push(
      builder.operand(ir::Operand::from_register(ir::RegisterIdx(1), i32)));
  sw_args.push(builder.operand(ir::Operand::from_block(sw_default, i32)));
  sw_args.push(builder.operand(ir::Operand::from_immutable(one, i32)));
  sw_args.push(builder.operand(ir::Operand::from_block(sw_case1, i32)));
  sw_args.push(builder.operand(ir::Operand::from_immutable(two, i32)));
  sw_args.push(builder.operand(ir::Operand::from_block(sw_case2, i32)));
  const ir::InstructionIdx inst_sw =
      builder.instr({.op = ir::Opcode::Switch,
                     .flags = {},
                     .dst = ir::RegisterIdx(base::INVALID_IDX),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = sw_args.finish()});
  ir::InstrSeq sw_instrs;
  sw_instrs.push(inst_sw);
  builder.set_block_instrs(sw_entry, sw_instrs.finish());
  ir::BlockParamSeq sw_params;
  sw_params.push(builder.block_param({.type = i32, .reg = ir::RegisterIdx(1)}));
  builder.set_block_params(sw_entry, sw_params.finish());
  ir::TypeSeq sw_fn_params;
  sw_fn_params.push(builder.ref_type(i32));
  ir::BlockSeq sw_blocks;
  sw_blocks.push(sw_entry);
  sw_blocks.push(sw_default);
  sw_blocks.push(sw_case1);
  sw_blocks.push(sw_case2);
  builder.function({
      .meta = {.return_type = i32,
               .param_types = sw_fn_params.finish(),
               .name = interner.intern("sw"),
               .path = str::EMPTY_STRING_ID,
               .kind = ir::SymbolKind::Foreign,
               .generics = ir::TypeIdxRange{}},
      .blocks = sw_blocks.finish(),
  });

  ir::VerifiedStorage storage = std::move(builder).build().unwrap();
  LlvmIrEmitter emitter(module.get(), std::move(storage), &interner,
                        host_target(), true);

  std::move(emitter).emit();

  CHECK(!::llvm::verifyModule(*module));

  std::string ir_str;
  ::llvm::raw_string_ostream os(ir_str);
  module->print(os, nullptr);

  CHECK(ir_str.find("br i1") != std::string::npos);
  CHECK(ir_str.find("switch i32") != std::string::npos);
}

TEST_CASE("Emit memory instructions") {
  ::llvm::LLVMContext context;
  std::unique_ptr<::llvm::Module> module =
      std::make_unique<::llvm::Module>("memory_test", context);
  CHECK(codegen::llvm::configure_target(*module, host_target()).is_ok());

  ir::SymbolTable interner(mem::page_size());
  ir::StorageBuilder builder;

  const ir::TypeIdx i32 = builder.primitive(ir::TypeTag::I32);
  ir::TypeSeq pair_fields;
  pair_fields.push(builder.ref_type(i32));
  pair_fields.push(builder.ref_type(i32));
  const ir::TypeIdx pair = builder.struct_type(
      interner.intern("Pair"), pair_fields.finish(), ir::TypeIdxRange{});

  auto imm_op = [&](ir::ImmutableIdx imm, ir::TypeIdx ty) {
    return builder.operand(ir::Operand::from_immutable(imm, ty));
  };
  auto reg_op = [&](ir::RegisterIdx reg, ir::TypeIdx ty) {
    return builder.operand(ir::Operand::from_register(reg, ty));
  };

  const ir::ImmutableIdx one =
      builder.immutable({.type = i32, .data = {.i32_value = 1}});
  const ir::ImmutableIdx val42 =
      builder.immutable({.type = i32, .data = {.i32_value = 42}});
  const ir::ImmutableIdx val7 =
      builder.immutable({.type = i32, .data = {.i32_value = 7}});
  const ir::ImmutableIdx zero =
      builder.immutable({.type = i32, .data = {.i32_value = 0}});

  ir::InstrSeq instrs;
  auto unary = [&](ir::Opcode op, ir::OperandIdx arg, ir::RegisterIdx dst,
                   ir::TypeIdx dst_ty) {
    ir::OperandSeq args;
    args.push(arg);
    const ir::InstructionIdx inst =
        builder.instr({.op = op,
                       .flags = {},
                       .dst = dst,
                       .measure = ir::TypeIdx::invalid(),
                       .operands = args.finish()});
    instrs.push(inst);
    builder.reg({.type = dst_ty, .def_idx = inst});
    return inst;
  };

  // p = alloca i32; store 42 -> [p]; v = load [p]
  const ir::InstructionIdx inst_alloc =
      builder.instr({.op = ir::Opcode::Alloca,
                     .flags = {},
                     .dst = ir::RegisterIdx(0),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = {imm_op(one, i32), 1}});
  instrs.push(inst_alloc);
  builder.reg({.type = i32, .def_idx = inst_alloc});
  ir::OperandSeq store_args;
  store_args.push(imm_op(val42, i32));
  store_args.push(
      reg_op(ir::RegisterIdx(0), ir::primitive_idx(ir::TypeTag::Ptr)));
  instrs.push(builder.instr({.op = ir::Opcode::Store,
                             .flags = {},
                             .dst = ir::RegisterIdx(base::INVALID_IDX),
                             .measure = ir::TypeIdx::invalid(),
                             .operands = store_args.finish()}));
  unary(ir::Opcode::Load,
        reg_op(ir::RegisterIdx(0), ir::primitive_idx(ir::TypeTag::Ptr)),
        ir::RegisterIdx(1), i32);

  // atomic store/load/rmw/cmpxchg + fence
  ir::OperandSeq astore_args;
  astore_args.push(imm_op(val7, i32));
  astore_args.push(
      reg_op(ir::RegisterIdx(0), ir::primitive_idx(ir::TypeTag::Ptr)));
  instrs.push(builder.instr({.op = ir::Opcode::AtomicStore,
                             .flags = {},
                             .dst = ir::RegisterIdx(base::INVALID_IDX),
                             .measure = ir::TypeIdx::invalid(),
                             .operands = astore_args.finish()}));
  unary(ir::Opcode::AtomicLoad,
        reg_op(ir::RegisterIdx(0), ir::primitive_idx(ir::TypeTag::Ptr)),
        ir::RegisterIdx(2), i32);
  ir::OperandSeq rmw_args;
  rmw_args.push(
      reg_op(ir::RegisterIdx(0), ir::primitive_idx(ir::TypeTag::Ptr)));
  rmw_args.push(reg_op(ir::RegisterIdx(2), i32));
  const ir::InstructionIdx inst_rmw =
      builder.instr({.op = ir::Opcode::AtomicRmw,
                     .flags = {.rmw_op = ir::AtomicRmwOp::Add},
                     .dst = ir::RegisterIdx(3),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = rmw_args.finish()});
  instrs.push(inst_rmw);
  builder.reg({.type = i32, .def_idx = inst_rmw});

  // r4 = cmpxchg [r0] cmp r2 -> r3 : {i32, i1}
  ir::TypeSeq cmpxchg_fields;
  cmpxchg_fields.push(builder.ref_type(i32));
  cmpxchg_fields.push(builder.ref_type(builder.primitive(ir::TypeTag::I1)));
  const ir::TypeIdx pair_i1 =
      builder.struct_type(interner.intern("CmpXchgRes"),
                          cmpxchg_fields.finish(), ir::TypeIdxRange{});
  ir::OperandSeq cmpxchg_args;
  cmpxchg_args.push(
      reg_op(ir::RegisterIdx(0), ir::primitive_idx(ir::TypeTag::Ptr)));
  cmpxchg_args.push(reg_op(ir::RegisterIdx(2), i32));
  cmpxchg_args.push(reg_op(ir::RegisterIdx(3), i32));
  const ir::InstructionIdx inst_cmpxchg =
      builder.instr({.op = ir::Opcode::AtomicCompareExchange,
                     .flags = {},
                     .dst = ir::RegisterIdx(4),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = cmpxchg_args.finish()});
  instrs.push(inst_cmpxchg);
  builder.reg({.type = pair_i1, .def_idx = inst_cmpxchg});
  instrs.push(builder.instr({.op = ir::Opcode::Fence,
                             .flags = {},
                             .dst = ir::RegisterIdx(base::INVALID_IDX),
                             .measure = ir::TypeIdx::invalid(),
                             .operands = {}}));

  // ps = alloca Pair; p1 = gep [ps, 0, 1]; store r1 -> [p1]; f1 = load [p1]
  const ir::InstructionIdx inst_alloc_struct =
      builder.instr({.op = ir::Opcode::Alloca,
                     .flags = {},
                     .dst = ir::RegisterIdx(5),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = {imm_op(one, i32), 1}});
  instrs.push(inst_alloc_struct);
  builder.reg({.type = pair, .def_idx = inst_alloc_struct});
  ir::OperandSeq gep_args;
  gep_args.push(
      reg_op(ir::RegisterIdx(5), ir::primitive_idx(ir::TypeTag::Ptr)));
  gep_args.push(imm_op(zero, i32));
  gep_args.push(imm_op(one, i32));
  const ir::InstructionIdx inst_gep =
      builder.instr({.op = ir::Opcode::GetElementPtr,
                     .flags = {},
                     .dst = ir::RegisterIdx(6),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = gep_args.finish()});
  instrs.push(inst_gep);
  builder.reg(
      {.type = ir::primitive_idx(ir::TypeTag::Ptr), .def_idx = inst_gep});
  ir::OperandSeq field_store_args;
  field_store_args.push(reg_op(ir::RegisterIdx(1), i32));
  field_store_args.push(
      reg_op(ir::RegisterIdx(6), ir::primitive_idx(ir::TypeTag::Ptr)));
  instrs.push(builder.instr({.op = ir::Opcode::Store,
                             .flags = {},
                             .dst = ir::RegisterIdx(base::INVALID_IDX),
                             .measure = ir::TypeIdx::invalid(),
                             .operands = field_store_args.finish()}));
  unary(ir::Opcode::Load,
        reg_op(ir::RegisterIdx(6), ir::primitive_idx(ir::TypeTag::Ptr)),
        ir::RegisterIdx(7), i32);

  // Insert/extract roundtrip on the cmpxchg result struct.
  ir::OperandSeq ext_args;
  ext_args.push(reg_op(ir::RegisterIdx(4), pair_i1));
  ext_args.push(imm_op(zero, i32));
  const ir::InstructionIdx inst_ext =
      builder.instr({.op = ir::Opcode::ExtractValue,
                     .flags = {},
                     .dst = ir::RegisterIdx(8),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = ext_args.finish()});
  instrs.push(inst_ext);
  builder.reg({.type = i32, .def_idx = inst_ext});
  ir::OperandSeq ins_args;
  ins_args.push(reg_op(ir::RegisterIdx(4), pair_i1));
  ins_args.push(reg_op(ir::RegisterIdx(8), i32));
  ins_args.push(imm_op(zero, i32));
  const ir::InstructionIdx inst_ins =
      builder.instr({.op = ir::Opcode::InsertValue,
                     .flags = {},
                     .dst = ir::RegisterIdx(9),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = ins_args.finish()});
  instrs.push(inst_ins);
  builder.reg({.type = pair_i1, .def_idx = inst_ins});
  ir::OperandSeq ext_args2;
  ext_args2.push(reg_op(ir::RegisterIdx(9), pair_i1));
  ext_args2.push(imm_op(zero, i32));
  const ir::InstructionIdx inst_ext2 =
      builder.instr({.op = ir::Opcode::ExtractValue,
                     .flags = {},
                     .dst = ir::RegisterIdx(10),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = ext_args2.finish()});
  instrs.push(inst_ext2);
  builder.reg({.type = i32, .def_idx = inst_ext2});

  const ir::InstructionIdx inst_ret =
      builder.instr({.op = ir::Opcode::Ret,
                     .flags = {},
                     .dst = ir::RegisterIdx(base::INVALID_IDX),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = {reg_op(ir::RegisterIdx(10), i32), 1}});
  instrs.push(inst_ret);
  const ir::BlockIdx block =
      builder.block({.instrs = instrs.finish(), .block_params = {}});
  builder.function({
      .meta = {.return_type = i32,
               .param_types = {},
               .name = interner.intern("memtest"),
               .path = str::EMPTY_STRING_ID,
               .kind = ir::SymbolKind::Foreign,
               .generics = ir::TypeIdxRange{}},
      .blocks = {block, 1},
  });

  ir::VerifiedStorage storage = std::move(builder).build().unwrap();
  LlvmIrEmitter emitter(module.get(), std::move(storage), &interner,
                        host_target(), true);

  std::move(emitter).emit();

  CHECK(!::llvm::verifyModule(*module));

  std::string ir_str;
  ::llvm::raw_string_ostream os(ir_str);
  module->print(os, nullptr);

  CHECK(ir_str.find("atomicrmw") != std::string::npos);
  CHECK(ir_str.find("cmpxchg") != std::string::npos);
  CHECK(ir_str.find("getelementptr") != std::string::npos);
  CHECK(ir_str.find("extractvalue") != std::string::npos);
  CHECK(ir_str.find("insertvalue") != std::string::npos);
}

TEST_CASE("Emit ignores Drop markers") {
  ::llvm::LLVMContext context;
  std::unique_ptr<::llvm::Module> module =
      std::make_unique<::llvm::Module>("marker_test", context);
  CHECK(codegen::llvm::configure_target(*module, host_target()).is_ok());

  ir::SymbolTable interner(mem::page_size());
  ir::StorageBuilder builder;

  const ir::TypeIdx i32 = builder.primitive(ir::TypeTag::I32);
  const ir::ImmutableIdx one =
      builder.immutable({.type = i32, .data = {.i32_value = 1}});

  auto imm_op = [&](ir::ImmutableIdx imm, ir::TypeIdx ty) {
    return builder.operand(ir::Operand::from_immutable(imm, ty));
  };
  auto reg_op = [&](ir::RegisterIdx reg, ir::TypeIdx ty) {
    return builder.operand(ir::Operand::from_register(reg, ty));
  };

  ir::InstrSeq instrs;
  const ir::InstructionIdx inst_alloc =
      builder.instr({.op = ir::Opcode::Alloca,
                     .flags = {},
                     .dst = ir::RegisterIdx(0),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = {imm_op(one, i32), 1}});
  instrs.push(inst_alloc);
  builder.reg({.type = i32, .def_idx = inst_alloc});
  // Drop is an ownership marker only; no code is emitted for it.
  ir::OperandSeq drop_args;
  drop_args.push(
      reg_op(ir::RegisterIdx(0), ir::primitive_idx(ir::TypeTag::Ptr)));
  instrs.push(builder.instr({.op = ir::Opcode::Drop,
                             .flags = {},
                             .dst = ir::RegisterIdx(base::INVALID_IDX),
                             .measure = ir::TypeIdx::invalid(),
                             .operands = drop_args.finish()}));
  const ir::InstructionIdx inst_ret =
      builder.instr({.op = ir::Opcode::Ret,
                     .flags = {},
                     .dst = ir::RegisterIdx(base::INVALID_IDX),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = {}});
  instrs.push(inst_ret);
  const ir::BlockIdx block =
      builder.block({.instrs = instrs.finish(), .block_params = {}});
  builder.function({
      .meta = {.return_type = builder.primitive(ir::TypeTag::Void),
               .param_types = {},
               .name = interner.intern("markertest"),
               .path = str::EMPTY_STRING_ID,
               .kind = ir::SymbolKind::Foreign,
               .generics = ir::TypeIdxRange{}},
      .blocks = {block, 1},
  });

  ir::VerifiedStorage storage = std::move(builder).build().unwrap();
  LlvmIrEmitter emitter(module.get(), std::move(storage), &interner,
                        host_target(), true);

  std::move(emitter).emit();

  CHECK(!::llvm::verifyModule(*module));

  std::string ir_str;
  ::llvm::raw_string_ostream os(ir_str);
  module->print(os, nullptr);

  CHECK(ir_str.find("drop") == std::string::npos);
}

TEST_CASE("Emit with backtrace names the entry for the walk") {
  ::llvm::LLVMContext context;
  std::unique_ptr<::llvm::Module> module =
      std::make_unique<::llvm::Module>("backtrace_test", context);
  CHECK(codegen::llvm::configure_target(*module, host_target()).is_ok());

  ir::SymbolTable interner(mem::page_size());
  ir::StorageBuilder builder;

  const ir::InstructionIdx inst_ret =
      builder.instr({.op = ir::Opcode::Ret,
                     .flags = {},
                     .dst = ir::RegisterIdx(base::INVALID_IDX),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = {}});
  ir::InstrSeq instrs;
  instrs.push(inst_ret);
  const ir::BlockIdx block =
      builder.block({.instrs = instrs.finish(), .block_params = {}});
  builder.function({
      .meta = {.return_type = builder.primitive(ir::TypeTag::Void),
               .param_types = {},
               .name = interner.intern("main"),
               .path = str::EMPTY_STRING_ID,
               .kind = ir::SymbolKind::Free,
               .generics = ir::TypeIdxRange{}},
      .blocks = {block, 1},
  });

  ir::VerifiedStorage storage = std::move(builder).build().unwrap();
  LlvmIrEmitter emitter(module.get(), std::move(storage), &interner,
                        host_target(), /*emit_entry=*/true,
                        /*exported_functions=*/{},
                        /*freestanding=*/false, /*overlay=*/nullptr,
                        /*profiler=*/nullptr, /*backtrace=*/true);

  EmittedBacktrace named = std::move(emitter).emit();

  CHECK(!::llvm::verifyModule(*module));
  // The table names the entry by its source spelling, not the renamed
  // symbol the wrapper calls through.
  CHECK(named.functions.size() == 1);
  if (named.functions.size() != 1) {
    return;
  }
  CHECK(named.functions[0].name == "main");
  // The optimizer would fold the entry into its wrapper and leave the
  // walk no named frame at all; one missed inlining on a function
  // called once is what keeps `main` standing.
  CHECK(named.functions[0].function != nullptr);
  if (named.functions[0].function != nullptr) {
    CHECK(named.functions[0].function->getName().contains(
        symbol::runtime_symbol("entry")));
    CHECK(named.functions[0].function->hasFnAttribute(
        ::llvm::Attribute::NoInline));
  }
  define_backtrace_table(*module, named.functions);
  ::llvm::GlobalVariable* slot =
      module->getNamedGlobal(symbol::runtime_symbol("backtrace_entries"));
  CHECK(slot != nullptr);
  if (slot != nullptr) {
    CHECK(slot->hasInitializer());
  }
  std::string ir_str;
  ::llvm::raw_string_ostream os(ir_str);
  module->print(os, nullptr);
  CHECK(ir_str.find(symbol::runtime_symbol("backtrace_array")) !=
        std::string::npos);
}

namespace {

// A program with one call: `main` calls `helper`, so the emission has
// a call site to record. Built fresh per case, since the builder is
// consumed on the way out.
ir::VerifiedStorage call_site_ir(ir::SymbolTable* interner,
                                 ir::InstructionIdx* call_out) {
  ir::StorageBuilder builder;

  const ir::InstructionIdx helper_ret =
      builder.instr({.op = ir::Opcode::Ret,
                     .flags = {},
                     .dst = ir::RegisterIdx(base::INVALID_IDX),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = {}});
  ir::InstrSeq helper_instrs;
  helper_instrs.push(helper_ret);
  const ir::BlockIdx helper_block =
      builder.block({.instrs = helper_instrs.finish(), .block_params = {}});
  const ir::FunctionIdx helper = builder.function({
      .meta = {.return_type = builder.primitive(ir::TypeTag::Void),
               .param_types = {},
               .name = interner->intern("helper"),
               .path = str::EMPTY_STRING_ID,
               .kind = ir::SymbolKind::Free,
               .generics = ir::TypeIdxRange{}},
      .blocks = {helper_block, 1},
  });

  ir::OperandSeq call_args;
  call_args.push(builder.operand(ir::Operand::from_function(
      helper, ir::primitive_idx(ir::TypeTag::Function))));
  const ir::InstructionIdx call =
      builder.instr({.op = ir::Opcode::Call,
                     .flags = {},
                     .dst = ir::RegisterIdx(base::INVALID_IDX),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = call_args.finish()});
  const ir::InstructionIdx main_ret =
      builder.instr({.op = ir::Opcode::Ret,
                     .flags = {},
                     .dst = ir::RegisterIdx(base::INVALID_IDX),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = {}});
  ir::InstrSeq main_instrs;
  main_instrs.push(call);
  main_instrs.push(main_ret);
  const ir::BlockIdx main_block =
      builder.block({.instrs = main_instrs.finish(), .block_params = {}});
  builder.function({
      .meta = {.return_type = builder.primitive(ir::TypeTag::Void),
               .param_types = {},
               .name = interner->intern("main"),
               .path = str::EMPTY_STRING_ID,
               .kind = ir::SymbolKind::Free,
               .generics = ir::TypeIdxRange{}},
      .blocks = {main_block, 1},
  });

  *call_out = call;
  return std::move(builder).build().unwrap();
}

}  // namespace

TEST_CASE("Emit with backtrace records call sites") {
  ::llvm::LLVMContext context;
  std::unique_ptr<::llvm::Module> module =
      std::make_unique<::llvm::Module>("callsite_test", context);
  CHECK(codegen::llvm::configure_target(*module, host_target()).is_ok());

  ir::SymbolTable interner(mem::page_size());
  ir::InstructionIdx call = ir::InstructionIdx::invalid();
  ir::VerifiedStorage storage = call_site_ir(&interner, &call);
  CHECK(call.is_valid());
  if (!call.is_valid()) {
    return;
  }
  // Three instructions: the helper's return, the call, and main's
  // return. Only the call carries a site.
  std::vector<diag::Span> spans(3);
  std::vector<str::StringPoolId> sites(3, str::EMPTY_STRING_ID);
  spans[call.idx] = diag::Span{.file = 7, .offset = 20, .length = 1};
  sites[call.idx] = interner.intern("main.al:2:3");

  LlvmIrEmitter emitter(module.get(), std::move(storage), &interner,
                        host_target(), /*emit_entry=*/false,
                        /*exported_functions=*/{},
                        /*freestanding=*/false, /*overlay=*/nullptr,
                        /*profiler=*/nullptr, /*backtrace=*/true, spans, sites);

  EmittedBacktrace named = std::move(emitter).emit();

  CHECK(!::llvm::verifyModule(*module));
  CHECK(named.sites.size() == 1);
  if (named.sites.size() != 1) {
    return;
  }
  CHECK(named.sites[0].site == "main.al:2:3");
  define_callsite_table(*module, named.sites);
  ::llvm::GlobalVariable* slot =
      module->getNamedGlobal(symbol::runtime_symbol("callsite_entries"));
  CHECK(slot != nullptr);
  if (slot != nullptr) {
    CHECK(slot->hasInitializer());
  }
  std::string ir_str;
  ::llvm::raw_string_ostream os(ir_str);
  module->print(os, nullptr);
  CHECK(ir_str.find(symbol::runtime_symbol("callsite_array")) !=
        std::string::npos);
  CHECK(ir_str.find("main.al:2:3") != std::string::npos);
}

TEST_CASE("Emit without backtrace records no call sites") {
  ::llvm::LLVMContext context;
  std::unique_ptr<::llvm::Module> module =
      std::make_unique<::llvm::Module>("no_callsite_test", context);
  CHECK(codegen::llvm::configure_target(*module, host_target()).is_ok());

  ir::SymbolTable interner(mem::page_size());
  ir::InstructionIdx call = ir::InstructionIdx::invalid();
  ir::VerifiedStorage storage = call_site_ir(&interner, &call);
  CHECK(call.is_valid());
  if (!call.is_valid()) {
    return;
  }
  std::vector<diag::Span> spans(3);
  std::vector<str::StringPoolId> sites(3, str::EMPTY_STRING_ID);
  spans[call.idx] = diag::Span{.file = 7, .offset = 20, .length = 1};
  sites[call.idx] = interner.intern("main.al:2:3");

  LlvmIrEmitter emitter(module.get(), std::move(storage), &interner,
                        host_target(), /*emit_entry=*/false,
                        /*exported_functions=*/{},
                        /*freestanding=*/false, /*overlay=*/nullptr,
                        /*profiler=*/nullptr, /*backtrace=*/false, spans,
                        sites);

  EmittedBacktrace named = std::move(emitter).emit();

  CHECK(!::llvm::verifyModule(*module));
  CHECK(named.sites.empty());
  std::string ir_str;
  ::llvm::raw_string_ostream os(ir_str);
  module->print(os, nullptr);
  CHECK(ir_str.find(symbol::runtime_symbol("callsite_array")) ==
        std::string::npos);
}

TEST_CASE("A checked build emits the overflow check") {
  ::llvm::LLVMContext context;
  std::unique_ptr<::llvm::Module> module =
      std::make_unique<::llvm::Module>("checked_add_test", context);
  CHECK(codegen::llvm::configure_target(*module, host_target()).is_ok());

  ir::SymbolTable interner(mem::page_size());
  ir::VerifiedStorage storage = add_one_ir(&interner);
  overlay::Overlay checks = overlay::build(*storage, true, false, {});
  LlvmIrEmitter emitter(module.get(), std::move(storage), &interner,
                        host_target(), true, /*exported_functions=*/{},
                        /*freestanding=*/false, /*overlay=*/&checks);
  std::move(emitter).emit();

  CHECK(!::llvm::verifyModule(*module));
  std::string ir_str;
  ::llvm::raw_string_ostream os(ir_str);
  module->print(os, nullptr);
  CHECK(ir_str.find("llvm.sadd.with.overflow.i32") != std::string::npos);
  CHECK(ir_str.find(symbol::runtime_symbol("check_overflow")) !=
        std::string::npos);
}

TEST_CASE("An unchecked build emits the plain add") {
  ::llvm::LLVMContext context;
  std::unique_ptr<::llvm::Module> module =
      std::make_unique<::llvm::Module>("unchecked_add_test", context);
  CHECK(codegen::llvm::configure_target(*module, host_target()).is_ok());

  ir::SymbolTable interner(mem::page_size());
  ir::VerifiedStorage storage = add_one_ir(&interner);
  LlvmIrEmitter emitter(module.get(), std::move(storage), &interner,
                        host_target(), true);
  std::move(emitter).emit();

  CHECK(!::llvm::verifyModule(*module));
  std::string ir_str;
  ::llvm::raw_string_ostream os(ir_str);
  module->print(os, nullptr);
  CHECK(ir_str.find(symbol::runtime_symbol("check_overflow")) ==
        std::string::npos);
  CHECK(ir_str.find("sadd.with.overflow") == std::string::npos);
}

TEST_CASE("Inline hints reach the emitted functions") {
  ::llvm::LLVMContext context;
  std::unique_ptr<::llvm::Module> module =
      std::make_unique<::llvm::Module>("llvm_ir_emitter_inline_test", context);
  CHECK(codegen::llvm::configure_target(*module, host_target()).is_ok());

  ir::SymbolTable interner(mem::page_size());
  const ir::TypeIdx i32 = ir::primitive_idx(ir::TypeTag::I32);
  ir::StorageBuilder builder;
  const std::array<std::string_view, 3> names = {"always", "hint", "never"};
  const std::array<ir::InlineKind, 3> kinds = {
      ir::InlineKind::Always, ir::InlineKind::Hint, ir::InlineKind::Never};
  const std::array<::llvm::Attribute::AttrKind, 3> attrs = {
      ::llvm::Attribute::AlwaysInline, ::llvm::Attribute::InlineHint,
      ::llvm::Attribute::NoInline};
  for (usize i = 0; i < names.size(); ++i) {
    const ir::OperandIdx returned = builder.operand(ir::Operand::from_immutable(
        builder.immutable(ir::Immutable{.type = i32, .data = {.i32_value = 0}}),
        i32));
    ir::InstrSeq instrs;
    instrs.push(builder.instr({.op = ir::Opcode::Ret,
                               .flags = {},
                               .dst = ir::RegisterIdx(base::INVALID_IDX),
                               .measure = ir::TypeIdx::invalid(),
                               .operands = {returned, 1}}));
    const ir::BlockIdx block =
        builder.block({.instrs = instrs.finish(), .block_params = {}});
    builder.function({.meta = {.return_type = i32,
                               .param_types = {},
                               .name = interner.intern(names[i]),
                               .path = str::EMPTY_STRING_ID,
                               .kind = ir::SymbolKind::Free,
                               .generics = ir::TypeIdxRange{},
                               .inline_kind = kinds[i]},
                      .blocks = {block, 1}});
  }
  LlvmIrEmitter emitter(module.get(), std::move(builder).build().unwrap(),
                        &interner, host_target(), true);
  std::move(emitter).emit();
  CHECK(!::llvm::verifyModule(*module));
  usize checked = 0;
  for (::llvm::Function& function : *module) {
    if (function.isDeclaration()) {
      continue;
    }
    CHECK(checked < attrs.size());
    if (checked >= attrs.size()) {
      break;
    }
    CHECK(function.hasFnAttribute(attrs[checked]));
    ++checked;
  }
  CHECK(checked == names.size());
}

}  // namespace codegen::llvm
