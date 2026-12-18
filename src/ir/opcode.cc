// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "ir/opcode.h"

namespace ir {

const char* opcode_to_str(const Opcode opcode) {
  using O = Opcode;
  switch (opcode) {
    case O::Noop: return "Noop";

    case O::Alloca: return "Alloca";
    case O::Load: return "Load";
    case O::Store: return "Store";
    case O::GetElementPtr: return "GetElementPtr";
    case O::ElemOffset: return "ElemOffset";
    case O::ExtractValue: return "ExtractValue";
    case O::InsertValue: return "InsertValue";
    case O::Memcopy: return "Memcopy";

    case O::IntAdd: return "IntAdd";
    case O::IntSub: return "IntSub";
    case O::IntMul: return "IntMul";
    case O::IntDiv: return "IntDiv";
    case O::UintDiv: return "UintDiv";
    case O::IntRem: return "IntRem";
    case O::UintRem: return "UintRem";

    case O::FAdd: return "FAdd";
    case O::FSub: return "FSub";
    case O::FMul: return "FMul";
    case O::FDiv: return "FDiv";
    case O::FNeg: return "FNeg";

    case O::CompValue: return "CompValue";
    case O::CompStrByte: return "CompStrByte";
    case O::CompStrSlice: return "CompStrSlice";
    case O::CompVariantTag: return "CompVariantTag";
    case O::CompField: return "CompField";
    case O::CompArrayIndex: return "CompArrayIndex";
    case O::CompMakeVariant: return "CompMakeVariant";
    case O::CompStrLen: return "CompStrLen";
    case O::FunctionPointer: return "FunctionPointer";
    case O::InlineAsm: return "InlineAsm";

    case O::And: return "And";
    case O::Or: return "Or";
    case O::Xor: return "Xor";
    case O::ShiftLeft: return "ShiftLeft";
    case O::ArithmeticShiftRight: return "ArithmeticShiftRight";
    case O::LogicalShiftRight: return "LogicalShiftRight";
    case O::Not: return "Not";
    case O::BitReverse: return "BitReverse";

    case O::Eq: return "Eq";
    case O::Ne: return "Ne";
    case O::Le: return "Le";
    case O::Lt: return "Lt";
    case O::Ge: return "Ge";
    case O::Gt: return "Gt";

    case O::TypeCast: return "TypeCast";
    case O::TypeSizeOf: return "TypeSizeOf";
    case O::TypeAlignOf: return "TypeAlignOf";

    case O::Select: return "Select";

    case O::Br: return "Br";
    case O::CondBr: return "CondBr";
    case O::Switch: return "Switch";
    case O::Call: return "Call";
    case O::Ret: return "Ret";
    case O::Unreachable: return "Unreachable";

    case O::AtomicLoad: return "AtomicLoad";
    case O::AtomicStore: return "AtomicStore";
    case O::AtomicRmw: return "AtomicRmw";
    case O::AtomicCompareExchange: return "AtomicCompareExchange";

    case O::Fence: return "Fence";

    case O::Move: return "Move";
    case O::Drop: return "Drop";
    case O::Borrow: return "Borrow";

    case O::IntAddWrap: return "IntAddWrap";
    case O::IntSubWrap: return "IntSubWrap";
    case O::IntMulWrap: return "IntMulWrap";

    case O::EnumTagLoad: return "EnumTagLoad";
    case O::EnumTagSet: return "EnumTagSet";
    case O::EnumFieldAddr: return "EnumFieldAddr";
    case O::ParametricDrop: return "ParametricDrop";
    case O::Memset:
      return "Memset";

      // case O::BorrowBegin: return "BorrowBegin";
      // case O::BorrowEnd: return "BorrowEnd";

      // case O::VecSplat: return "VecSplat";
      // case O::VecExtract: return "VecExtract";
      // case O::VecInsert: return "VecInsert";
      // case O::VecReduce: return "VecReduce";
  }
}

}  // namespace ir
