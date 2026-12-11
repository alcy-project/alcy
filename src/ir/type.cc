// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "ir/type.h"

#include "debug/fatal.h"

namespace ir {

const char* type_to_str(TypeTag tag) {
  using T = TypeTag;
  switch (tag) {
    case T::Void: return "void";
    case T::I1: return "i1";
    case T::I8: return "i8";
    case T::I16: return "i16";
    case T::I32: return "i32";
    case T::I64: return "i64";
    // case T::I128: return "i128";
    case T::U8: return "u8";
    case T::U16: return "u16";
    case T::U32: return "u32";
    case T::U64: return "u64";
    case T::Isize: return "isize";
    case T::Usize: return "usize";
    // case T::U128: return "u128";
    // case T::F16: return "f16";
    case T::F32: return "f32";
    case T::F64: return "f64";
    // case T::F128: return "f128";
    case T::Str: return "str";
    case T::Char: return "char";
    case T::Rune: return "rune";
    case T::Ptr: return "ptr";
    case T::Ref: return "ref";
    case T::MutRef: return "mut_ref";
    case T::RawPtr: return "raw_ptr";
    case T::RawMutPtr: return "raw_mut_ptr";

    case T::Struct: return "struct";
    case T::Array: return "array";
    case T::Slice: return "slice";
    case T::Function: return "function";
    case T::Func: return "closure";
    case T::Enum: return "enum";
    case T::Never: return "never";
    case T::Tuple: return "tuple";
    case T::Error: return "error";
    case T::Const: return "const";
    case T::Param: return "param";
    default: UNREACHABLE();
  }
}

}  // namespace ir
