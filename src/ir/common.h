// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include "fpag/base/idx.h"
#include "fpag/base/idx_range.h"
#include "fpag/base/numeric.h"

namespace ir {

namespace details {
template <typename T>
using Idx = base::Idx<T, base::IdxBaseType>;
}

struct Function;
using FunctionIdx = details::Idx<Function>;
using FunctionIdxRange = base::IdxRange<FunctionIdx>;

struct Block;
using BlockIdx = details::Idx<Block>;
using BlockIdxRange = base::IdxRange<BlockIdx>;

struct BlockParam;
using BlockParamIdx = details::Idx<BlockParam>;
using BlockParamIdxRange = base::IdxRange<BlockParamIdx>;

struct Immutable;
using ImmutableIdx = details::Idx<Immutable>;
using ImmutableIdxRange = base::IdxRange<ImmutableIdx>;

struct Register;
using RegisterIdx = details::Idx<Register>;
using RegisterIdxRange = base::IdxRange<RegisterIdx>;

struct Instruction;
using InstructionIdx = details::Idx<Instruction>;
using InstructionIdxRange = base::IdxRange<InstructionIdx>;

struct ExternalFunction;
using ExternalFunctionIdx = details::Idx<ExternalFunction>;
using ExternalFunctionIdxRange = base::IdxRange<ExternalFunctionIdx>;

struct ParametricCallee;
using ParametricCalleeIdx = details::Idx<ParametricCallee>;

struct InlineAsm;
using InlineAsmIdx = details::Idx<InlineAsm>;

struct InlineAsmOperand;
using InlineAsmOperandIdx = details::Idx<InlineAsmOperand>;
using InlineAsmOperandIdxRange = base::IdxRange<InlineAsmOperandIdx>;

struct InlineAsmClobber;
using InlineAsmClobberIdx = details::Idx<InlineAsmClobber>;
using InlineAsmClobberIdxRange = base::IdxRange<InlineAsmClobberIdx>;

struct Operand;
using OperandIdx = details::Idx<Operand>;
using OperandIdxRange = base::IdxRange<OperandIdx>;

enum class TypeTag : u8;
struct TypeNode;
using TypeIdx = details::Idx<TypeNode>;
using TypeIdxRange = base::IdxRange<TypeIdx>;

struct StructType;
using StructTypeIdx = details::Idx<StructType>;

struct TypeLayoutHints;
using TypeLayoutHintsIdx = details::Idx<TypeLayoutHints>;
using TypeLayoutHintsIdxRange = base::IdxRange<TypeLayoutHintsIdx>;

struct ArrayType;
using ArrayTypeIdx = details::Idx<ArrayType>;

struct SliceType;
using SliceTypeIdx = details::Idx<SliceType>;

struct EnumType;
using EnumTypeIdx = details::Idx<EnumType>;

struct EnumVariantType;
using EnumVariantTypeIdx = details::Idx<EnumVariantType>;
using EnumVariantTypeIdxRange = base::IdxRange<EnumVariantTypeIdx>;

struct RefType;
using RefTypeIdx = details::Idx<RefType>;

struct TupleType;
using TupleTypeIdx = details::Idx<TupleType>;

struct FuncType;
using FuncTypeIdx = details::Idx<FuncType>;

struct ConstType;
using ConstTypeIdx = details::Idx<ConstType>;

}  // namespace ir
