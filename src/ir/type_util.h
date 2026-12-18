// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <vector>

#include "ir/common.h"
#include "ir/type.h"

namespace ir {

struct StorageState;

inline constexpr bool is_integer_type(TypeTag tag) {
  using T = TypeTag;
  switch (tag) {
    case T::I1:
    case T::I8:
    case T::I16:
    case T::I32:
    case T::I64:
    // case T::I128:
    case T::U8:
    case T::Char:
    case T::Rune:
    case T::U16:
    case T::U32:
    case T::U64:
    case T::Isize:
    case T::Usize:
      // case T::U128:
      return true;
    default: return false;
  }
}

inline constexpr bool is_signed_integer_type(TypeTag tag) {
  using T = TypeTag;
  switch (tag) {
    // Currently not containing I1 as a signed integer
    // case T::I1:
    case T::I8:
    case T::I16:
    case T::I32:
    case T::I64:
    case T::Isize: return true;
    default: return false;
  }
}

inline constexpr bool is_unsigned_integer_type(TypeTag tag) {
  using T = TypeTag;
  switch (tag) {
    case T::U8:
    case T::U16:
    case T::U32:
    case T::U64:
    case T::Usize: return true;
    default: return false;
  }
}

inline constexpr bool is_float_type(TypeTag tag) {
  using T = TypeTag;
  switch (tag) {
    case T::F32:
    case T::F64: return true;
    default: return false;
  }
}

// `*T` and `*mut T`: thin, Copy, and outside the region system.
inline constexpr bool is_raw_ptr_type(TypeTag tag) {
  return tag == TypeTag::RawPtr || tag == TypeTag::RawMutPtr;
}

// Every pointer-shaped tag: the opaque runtime pointer, region-tracked
// references, and raw pointers.
inline constexpr bool is_pointer_type(TypeTag tag) {
  return tag == TypeTag::Ptr || tag == TypeTag::Ref || tag == TypeTag::MutRef ||
         is_raw_ptr_type(tag);
}

// The tags whose type node names a pointee in its payload.
inline constexpr bool has_pointer_payload(TypeTag tag) {
  return tag == TypeTag::Ref || tag == TypeTag::MutRef || is_raw_ptr_type(tag);
}

// The unsigned tag of the same width, for the tags that have one.
// Reinterpreting a signed value through it preserves every bit, which
// is how a magnitude gets widened without re-extending the sign.
inline constexpr TypeTag unsigned_integer_type(TypeTag tag) {
  using T = TypeTag;
  switch (tag) {
    case T::I8: return T::U8;
    case T::I16: return T::U16;
    case T::I32: return T::U32;
    case T::I64: return T::U64;
    default: return tag;
  }
}

// Whether a type names a `Param` anywhere its parts can: a nominal
// instance's arguments or fields, a reference's pointee, a sequence's
// element, a tuple's parts, or a function's signature. A signature that
// names one has no layout to lower; the specialization pass is what
// settles it. Answers are kept per type in the state, so a repeated
// question is an array read.
[[nodiscard]] bool type_names_param(const StorageState& state, TypeIdx type);

// The width a shift count is taken modulo, and the width an asm operand
// must have: the tag's own bits, with the pointer-width tags resolved
// against the target.
inline constexpr u32 integer_bits(TypeTag tag, PointerWidth width) {
  switch (tag) {
    case TypeTag::I1: return 1;
    case TypeTag::I8:
    case TypeTag::U8:
    case TypeTag::Char: return 8;
    case TypeTag::I16:
    case TypeTag::U16: return 16;
    case TypeTag::I32:
    case TypeTag::U32:
    case TypeTag::Rune: return 32;
    case TypeTag::Isize:
    case TypeTag::Usize: return width == PointerWidth::W64 ? 64 : 32;
    default: return 64;
  }
}

// The fixed width a pointer-width spelling is served by on `width`:
// `usize` shares its layout with `u64` on a 64-bit target and with
// `u32` on a 32-bit one; `isize` does the same with the signed
// spellings. Every other tag answers itself.
[[nodiscard]] constexpr TypeTag pointer_width_tag(TypeTag tag,
                                                  PointerWidth width) {
  switch (tag) {
    case TypeTag::Usize:
      return width == PointerWidth::W64 ? TypeTag::U64 : TypeTag::U32;
    case TypeTag::Isize:
      return width == PointerWidth::W64 ? TypeTag::I64 : TypeTag::I32;
    default: return tag;
  }
}

}  // namespace ir
