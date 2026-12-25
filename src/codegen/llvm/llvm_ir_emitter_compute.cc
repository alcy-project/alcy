// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "codegen/llvm/common.h"
#include "codegen/llvm/llvm_ir_emitter.h"
#include "config/build_config.h"
#include "debug/dcheck.h"
#include "debug/dlog.h"
#include "debug/fatal.h"
#include "fpag/base/numeric.h"
#include "ir/common.h"
#include "ir/instruction.h"
#include "ir/opcode.h"
#include "ir/operand.h"
#include "ir/register.h"
#include "ir/storage.h"
#include "ir/type.h"
#include "ir/type_util.h"
#include "overlay/overlay.h"
#include "symbol/mangle.h"

#if BUILD_FLAG(IS_DEBUG)
#include "ir/formatter.h"  // IWYU pragma: keep
#endif

namespace codegen::llvm {

namespace {

::llvm::CmpInst::Predicate int_predicate(ir::Opcode op, bool is_signed) {
  using Op = ir::Opcode;
  using Pred = ::llvm::CmpInst::Predicate;
  switch (op) {
    case Op::Eq: return Pred::ICMP_EQ;
    case Op::Ne: return Pred::ICMP_NE;
    case Op::Lt: return is_signed ? Pred::ICMP_SLT : Pred::ICMP_ULT;
    case Op::Le: return is_signed ? Pred::ICMP_SLE : Pred::ICMP_ULE;
    case Op::Gt: return is_signed ? Pred::ICMP_SGT : Pred::ICMP_UGT;
    case Op::Ge: return is_signed ? Pred::ICMP_SGE : Pred::ICMP_UGE;
    default: return Pred::BAD_ICMP_PREDICATE;
  }
}

::llvm::CmpInst::Predicate float_predicate(ir::Opcode op) {
  using Op = ir::Opcode;
  using Pred = ::llvm::CmpInst::Predicate;
  switch (op) {
    case Op::Eq: return Pred::FCMP_OEQ;
    // `!=` is true when either side is NaN, so it is the unordered
    // predicate; the rest are ordered, which is what `==` and the
    // orderings mean.
    case Op::Ne: return Pred::FCMP_UNE;
    case Op::Lt: return Pred::FCMP_OLT;
    case Op::Le: return Pred::FCMP_OLE;
    case Op::Gt: return Pred::FCMP_OGT;
    case Op::Ge: return Pred::FCMP_OGE;
    default: return Pred::BAD_FCMP_PREDICATE;
  }
}

// Binary arithmetic and bitwise opcodes, each paired with a thunk that
// builds the LLVM instruction. Every one of these takes exactly two
// operands and writes `dst`, so a table replaces the switch: a new
// opcode is one row plus one one-line thunk rather than a case block.
// The builder methods disagree on their trailing fast-math and
// metadata parameters, and a member pointer cannot carry their
// defaults, so each thunk supplies what its method needs.
using Builder = LlvmIrEmitter::IRBuilder;
using BinaryEmit = ::llvm::Value* (*)(Builder&, ::llvm::Value*, ::llvm::Value*);

#define ALCY_BINARY(Name, Call)                                         \
  ::llvm::Value* Name(Builder& b, ::llvm::Value* l, ::llvm::Value* r) { \
    return Call;                                                        \
  }

ALCY_BINARY(emit_add, b.CreateAdd(l, r))
ALCY_BINARY(emit_sub, b.CreateSub(l, r))
ALCY_BINARY(emit_mul, b.CreateMul(l, r))
ALCY_BINARY(emit_sdiv, b.CreateSDiv(l, r))
ALCY_BINARY(emit_udiv, b.CreateUDiv(l, r))
ALCY_BINARY(emit_srem, b.CreateSRem(l, r))
ALCY_BINARY(emit_urem, b.CreateURem(l, r))
ALCY_BINARY(emit_fadd, b.CreateFAdd(l, r))
ALCY_BINARY(emit_fsub, b.CreateFSub(l, r))
ALCY_BINARY(emit_fmul, b.CreateFMul(l, r))
ALCY_BINARY(emit_fdiv, b.CreateFDiv(l, r))
ALCY_BINARY(emit_and, b.CreateAnd(l, r))
ALCY_BINARY(emit_or, b.CreateOr(l, r))
ALCY_BINARY(emit_xor, b.CreateXor(l, r))
ALCY_BINARY(emit_shl, b.CreateShl(l, r))
ALCY_BINARY(emit_ashr, b.CreateAShr(l, r))
ALCY_BINARY(emit_lshr, b.CreateLShr(l, r))

#undef ALCY_BINARY

struct BinaryOp {
  ir::Opcode op;
  BinaryEmit emit;
};

constexpr BinaryOp BINARY_OPS[] = {
    {ir::Opcode::IntAdd, &emit_add},
    {ir::Opcode::IntSub, &emit_sub},
    {ir::Opcode::IntMul, &emit_mul},
    {ir::Opcode::IntAddWrap, &emit_add},
    {ir::Opcode::IntSubWrap, &emit_sub},
    {ir::Opcode::IntMulWrap, &emit_mul},
    {ir::Opcode::IntDiv, &emit_sdiv},
    {ir::Opcode::UintDiv, &emit_udiv},
    {ir::Opcode::IntRem, &emit_srem},
    {ir::Opcode::UintRem, &emit_urem},
    {ir::Opcode::FAdd, &emit_fadd},
    {ir::Opcode::FSub, &emit_fsub},
    {ir::Opcode::FMul, &emit_fmul},
    {ir::Opcode::FDiv, &emit_fdiv},
    {ir::Opcode::And, &emit_and},
    {ir::Opcode::Or, &emit_or},
    {ir::Opcode::Xor, &emit_xor},
    {ir::Opcode::ShiftLeft, &emit_shl},
    {ir::Opcode::ArithmeticShiftRight, &emit_ashr},
    {ir::Opcode::LogicalShiftRight, &emit_lshr},
};

// The with-overflow intrinsic a source `+ - *` takes when the build
// checks: LLVM answers the wrapped value and the overflow condition in
// one pair, so the emitter never spells the condition itself.
::llvm::Intrinsic::ID with_overflow_intrinsic(ir::Opcode op, bool is_signed) {
  using Op = ir::Opcode;
  switch (op) {
    case Op::IntAdd:
      return is_signed ? ::llvm::Intrinsic::sadd_with_overflow
                       : ::llvm::Intrinsic::uadd_with_overflow;
    case Op::IntSub:
      return is_signed ? ::llvm::Intrinsic::ssub_with_overflow
                       : ::llvm::Intrinsic::usub_with_overflow;
    default:
      return is_signed ? ::llvm::Intrinsic::smul_with_overflow
                       : ::llvm::Intrinsic::umul_with_overflow;
  }
}

}  // namespace

void LlvmIrEmitter::emit_compute(const ir::Instruction& instr) {
  check_state();

  const ir::Instruction& i = instr;
  const ir::OperandIdxRange& ops = i.operands;

  using Op = ir::Opcode;

  for (const BinaryOp& entry : BINARY_OPS) {
    if (entry.op != i.op) {
      continue;
    }
    DCHECK(ops.size() == 2);
    const ir::Operand& lhs = storage_->operands()[ops.head()];
    const ir::Operand& rhs = storage_->operands()[ops.head() + 1];
    if (i.dst.is_valid()) {
      values_.add_register(i.dst,
                           entry.emit(*builder_, resolve_operand_value(lhs),
                                      resolve_operand_value(rhs)));
    }
    return;
  }

  switch (i.op) {
    case Op::Not: {
      DCHECK(ops.size() == 1);
      const ir::Operand& lhs = storage_->operands()[ops.head()];
      if (i.dst.is_valid()) {
        values_.add_register(i.dst,
                             builder_->CreateNot(resolve_operand_value(lhs)));
      }
      break;
    }
    case Op::BitReverse: {
      DCHECK(ops.size() == 1);
      const ir::Operand& lhs = storage_->operands()[ops.head()];
      ::llvm::Value* value = resolve_operand_value(lhs);
      if (i.dst.is_valid()) {
        values_.add_register(
            i.dst, builder_->CreateIntrinsic(::llvm::Intrinsic::bitreverse,
                                             value->getType(), value));
      }
      break;
    }
    case Op::FNeg: {
      DCHECK(ops.size() == 1);
      const ir::Operand& lhs = storage_->operands()[ops.head()];
      if (i.dst.is_valid()) {
        values_.add_register(i.dst,
                             builder_->CreateFNeg(resolve_operand_value(lhs)));
      }
      break;
    }
    case Op::Eq:
    case Op::Ne:
    case Op::Lt:
    case Op::Le:
    case Op::Gt:
    case Op::Ge: {
      DCHECK(ops.size() == 2);
      const ir::Operand& lhs = storage_->operands()[ops.head()];
      const ir::Operand& rhs = storage_->operands()[ops.head() + 1];
      const ir::TypeTag tag = storage_->types()[lhs.type.idx].tag;
      ::llvm::Value* lhs_val = resolve_operand_value(lhs);
      ::llvm::Value* rhs_val = resolve_operand_value(rhs);
      ::llvm::Value* result = nullptr;
      if (ir::is_integer_type(tag)) {
        result = builder_->CreateICmp(
            int_predicate(i.op, ir::is_signed_integer_type(tag)), lhs_val,
            rhs_val);
      } else if (ir::is_float_type(tag)) {
        result = builder_->CreateFCmp(float_predicate(i.op), lhs_val, rhs_val);
      } else if ((tag == ir::TypeTag::Ptr || tag == ir::TypeTag::Ref ||
                  tag == ir::TypeTag::MutRef || tag == ir::TypeTag::RawPtr ||
                  tag == ir::TypeTag::RawMutPtr) &&
                 (i.op == Op::Eq || i.op == Op::Ne)) {
        // References and raw pointers compare by address.
        result =
            builder_->CreateICmp(int_predicate(i.op, false), lhs_val, rhs_val);
      } else {
        DLOG("Unsupported comparison type: {}", tag);
        DCHECK(false);
        UNREACHABLE();
      }
      if (i.dst.is_valid()) {
        values_.add_register(i.dst, result);
      }
      break;
    }
    case Op::TypeCast: {
      DCHECK(ops.size() == 1);
      if (!i.dst.is_valid()) {
        break;
      }
      const ir::Operand& src = storage_->operands()[ops.head()];
      const ir::TypeTag src_tag = storage_->types()[src.type.idx].tag;
      const ir::Register& dst_reg = storage_->registers()[i.dst];
      const ir::TypeTag dst_tag = storage_->types()[dst_reg.type.idx].tag;
      ::llvm::Value* value = resolve_operand_value(src);
      ::llvm::Type* dst_ty = type(dst_reg.type);
      ::llvm::Value* result = nullptr;
      if (src_tag == dst_tag) {
        result = value;
      } else if (ir::is_integer_type(src_tag) && ir::is_integer_type(dst_tag)) {
        const u32 src_bits = value->getType()->getIntegerBitWidth();
        const u32 dst_bits = dst_ty->getIntegerBitWidth();
        if (dst_bits < src_bits) {
          result = builder_->CreateTrunc(value, dst_ty);
        } else if (ir::is_signed_integer_type(src_tag)) {
          result = builder_->CreateSExt(value, dst_ty);
        } else {
          result = builder_->CreateZExt(value, dst_ty);
        }
      } else if (ir::is_integer_type(src_tag) && ir::is_float_type(dst_tag)) {
        if (ir::is_signed_integer_type(src_tag)) {
          result = builder_->CreateSIToFP(value, dst_ty);
        } else {
          result = builder_->CreateUIToFP(value, dst_ty);
        }
      } else if (ir::is_float_type(src_tag) && ir::is_integer_type(dst_tag)) {
        // A cast saturates: NaN becomes zero and a value past the
        // destination takes its end, so every backend answers one
        // value. A bare `fptosi` answers poison.
        const ::llvm::Intrinsic::ID id = ir::is_signed_integer_type(dst_tag)
                                             ? ::llvm::Intrinsic::fptosi_sat
                                             : ::llvm::Intrinsic::fptoui_sat;
        result =
            builder_->CreateIntrinsic(id, {dst_ty, value->getType()}, {value});
      } else if (ir::is_float_type(src_tag) && ir::is_float_type(dst_tag)) {
        result = builder_->CreateFPCast(value, dst_ty);
      } else if (ir::is_integer_type(src_tag) &&
                 (dst_tag == ir::TypeTag::Ptr ||
                  dst_tag == ir::TypeTag::RawPtr ||
                  dst_tag == ir::TypeTag::RawMutPtr)) {
        // `0 as *T` and friends: the integer is normalized to the
        // pointer's own width before the bitcast, so a narrower
        // literal extends rather than trips the instruction's
        // operand rule.
        const u32 word_bits = width_ == ir::PointerWidth::W64 ? 64 : 32;
        ::llvm::Type* word_ty = width_ == ir::PointerWidth::W64
                                    ? builder_->getInt64Ty()
                                    : builder_->getInt32Ty();
        const u32 src_bits = value->getType()->getIntegerBitWidth();
        ::llvm::Value* as_word = value;
        if (src_bits < word_bits) {
          as_word = builder_->CreateZExt(value, word_ty);
        } else if (src_bits > word_bits) {
          as_word = builder_->CreateTrunc(value, word_ty);
        }
        result = builder_->CreateIntToPtr(as_word, dst_ty);
      } else if ((src_tag == ir::TypeTag::Ptr || src_tag == ir::TypeTag::Ref ||
                  src_tag == ir::TypeTag::MutRef ||
                  src_tag == ir::TypeTag::RawPtr ||
                  src_tag == ir::TypeTag::RawMutPtr) &&
                 ir::is_integer_type(dst_tag)) {
        // References ride as pointers; casts read the address. The
        // word-sized integer comes first, then the width the source
        // asked for.
        const u32 word_bits = width_ == ir::PointerWidth::W64 ? 64 : 32;
        ::llvm::Type* word_ty = width_ == ir::PointerWidth::W64
                                    ? builder_->getInt64Ty()
                                    : builder_->getInt32Ty();
        ::llvm::Value* as_word = builder_->CreatePtrToInt(value, word_ty);
        const u32 dst_bits = dst_ty->getIntegerBitWidth();
        if (dst_bits < word_bits) {
          as_word = builder_->CreateTrunc(as_word, dst_ty);
        } else if (dst_bits > word_bits) {
          as_word = builder_->CreateZExt(as_word, dst_ty);
        }
        result = as_word;
      } else if (value->getType()->isPointerTy() &&
                 (dst_tag == ir::TypeTag::Struct ||
                  dst_tag == ir::TypeTag::Array ||
                  dst_tag == ir::TypeTag::Tuple ||
                  dst_tag == ir::TypeTag::Enum)) {
        // Pointer reinterpretation (type-erased payloads): the value
        // stays identical, but the destination labels the pointee
        // type so later element access resolves it.
        result = value;
        values_.add_alloca_type(i.dst, dst_ty);
      } else if (value->getType()->isPointerTy() &&
                 (dst_tag == ir::TypeTag::RawPtr ||
                  dst_tag == ir::TypeTag::RawMutPtr)) {
        // A raw pointer's pointee comes from its type payload, so the
        // bitcast is the whole operation; nothing labels the alloca.
        result = value;
      } else if (value->getType()->isPointerTy() &&
                 (dst_tag == ir::TypeTag::Ref ||
                  dst_tag == ir::TypeTag::MutRef)) {
        // Relabelling a raw pointer as a reference: the address is
        // unchanged, and the destination carries the pointee type.
        result = value;
      } else {
        DLOG("Unsupported cast");
        DCHECK(false);
        UNREACHABLE();
      }
      values_.add_register(i.dst, result);
      break;
    }
    case Op::TypeSizeOf:
    case Op::TypeAlignOf: {
      DCHECK(i.measure.is_valid());
      ::llvm::Type* measured = type(i.measure);
      const ::llvm::DataLayout& layout = module_->getDataLayout();
      const u64 amount = i.op == Op::TypeSizeOf
                             ? layout.getTypeAllocSize(measured).getFixedValue()
                             : layout.getABITypeAlign(measured).value();
      ::llvm::Type* dst_ty = type(storage_->registers()[i.dst].type);
      values_.add_register(
          i.dst, ::llvm::ConstantInt::get(
                     ::llvm::cast<::llvm::IntegerType>(dst_ty), amount));
      break;
    }
    case Op::Select: {
      DCHECK(ops.size() == 3);
      ::llvm::Value* cond =
          resolve_operand_value(storage_->operands()[ops.head()]);
      ::llvm::Value* true_val =
          resolve_operand_value(storage_->operands()[ops.head() + 1]);
      ::llvm::Value* false_val =
          resolve_operand_value(storage_->operands()[ops.head() + 2]);
      if (i.dst.is_valid()) {
        values_.add_register(i.dst,
                             builder_->CreateSelect(cond, true_val, false_val));
      }
      break;
    }
    case Op::FunctionPointer: {
      // The address of a function as a value. A C convention value is
      // the pointer itself; an Alcy one is the pointer paired with a
      // null environment, the shape a closure call expects.
      DCHECK_EQ(ops.size(), 1u);
      const ir::Operand& callee = storage_->operands()[ops.head()];
      ::llvm::Value* fn = resolve_operand_function(callee);
      const ir::TypeIdx dst_type = storage_->registers()[i.dst].type;
      const ir::TypeNode dst_node = storage_->types()[dst_type.idx];
      const bool alcy_convention =
          dst_node.tag == ir::TypeTag::Func &&
          storage_->func_types()[dst_node.as_func()].convention ==
              ir::CallingConvention::Alcy;
      if (!alcy_convention) {
        values_.add_register(i.dst, fn);
        break;
      }
      ::llvm::Type* pair = type(dst_type);
      ::llvm::Value* value = ::llvm::UndefValue::get(pair);
      value = builder_->CreateInsertValue(value, fn, {0}, "fn.code");
      value = builder_->CreateInsertValue(
          value, ::llvm::Constant::getNullValue(builder_->getPtrTy()), {1},
          "fn.env");
      values_.add_register(i.dst, value);
      break;
    }
    case Op::Move:
    case Op::Borrow: {
      // Register alias; no code emitted. A slot aliases as the slot
      // itself, so both registers name the same bytes.
      DCHECK(ops.size() == 1);
      if (i.dst.is_valid()) {
        const ir::Operand& src = storage_->operands()[ops.head()];
        if (src.is<ir::RegisterIdx>()) {
          if (::llvm::Type* slot_type = values_.slot_type(src.as_register())) {
            values_.add_register(i.dst,
                                 values_.register_value(src.as_register()));
            values_.add_slot_type(i.dst, slot_type);
            break;
          }
        }
        values_.add_register(i.dst, resolve_operand_value(src));
      }
      break;
    }
    case Op::Drop: {
      // Ownership marker only; no code emitted.
      DCHECK(ops.size() <= 1);
      break;
    }
    default: {
      DLOG("Unknown compute opcode found: {}", i.op);
      UNREACHABLE();
    }
  }
}

// The overflow form of `+`, `-`, and `*` : LLVM answers the
// wrapped value and the condition in one pair, and the runtime check
// aborts when the condition is set and returns otherwise, so the caller
// keeps its block and answers the operation's value.
void LlvmIrEmitter::emit_checked_arith(const ir::Instruction& instr,
                                       const overlay::Entry& entry) {
  const ir::OperandIdxRange& ops = instr.operands;
  DCHECK(ops.size() == 2);
  const ir::Operand& lhs = storage_->operands()[ops.head()];
  const ir::Operand& rhs = storage_->operands()[ops.head() + 1];
  const ir::TypeTag tag = storage_->types()[lhs.type.idx].tag;
  ::llvm::Value* left = resolve_operand_value(lhs);
  ::llvm::Value* right = resolve_operand_value(rhs);
  const ::llvm::Intrinsic::ID id =
      with_overflow_intrinsic(instr.op, ir::is_signed_integer_type(tag));
  ::llvm::Value* pair =
      builder_->CreateIntrinsic(id, {left->getType()}, {left, right});
  ::llvm::Value* value = builder_->CreateExtractValue(pair, {0u});
  ::llvm::Value* overflow = builder_->CreateExtractValue(pair, {1u});
  emit_check(entry, overflow, symbol::runtime_symbol("check_overflow"));
  if (instr.dst.is_valid()) {
    values_.add_register(instr.dst, value);
  }
}

}  // namespace codegen::llvm
