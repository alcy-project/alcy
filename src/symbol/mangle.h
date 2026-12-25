// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "ir/common.h"
#include "ir/storage.h"
#include "ir/symbol_table.h"

// Deterministic encoding of a linkable symbol from the signature it
// names. Every symbol the compiler defines is encoded this way, so a
// source name can never collide with a C library entry point or with
// another Alcy item.
namespace symbol {

// What a symbol names. Two signatures encode to the same string only if
// every field matches, so the encoding is injective over this domain.
struct Signature {
  // Module path, `::`-separated, empty for the root. Each segment is
  // encoded with its own byte length, so a separator inside a segment
  // is safe.
  std::string path;
  // Source name of the item.
  std::string name;
  // The nominal an associated function or a method belongs to. Encoded
  // for those kinds, so two owners with a same-named member stay
  // distinct; invalid for a free function.
  ir::TypeIdx owner = ir::TypeIdx(base::INVALID_IDX);
  enum class Kind : u8 {
    // Not encoded: a C entry point, or the synthesized program entry.
    Foreign,
    // A free function.
    Free,
    // An associated function in an impl block, with no receiver.
    Assoc,
    // An inherent method, which takes a receiver.
    Method,
    // The compiler's own runtime entries: never produced from a
    // source item, so it can never collide with one. Encoded without
    // a version bump; see runtime_symbol.
    Runtime,
  };
  Kind kind = Kind::Foreign;
  // Type arguments of the instantiation, empty for a non-generic item.
  std::vector<ir::TypeIdx> generics;
};

// A type recovered from a symbol. Decoding never consults or builds a
// type table: a decoded type is a description, so a symbol stays
// readable without a program to interpret it in.
struct DecodedType {
  enum class Kind : u8 {
    // A primitive, carried by its source spelling ("i32", "bool").
    Prim,
    Str,
    // A slice: `parts[0]` is the element.
    Slice,
    Ref,
    MutRef,
    Ptr,
    RawPtr,
    RawMutPtr,
    Array,
    Tuple,
    Nominal,
    // A compile-time value argument; `count` carries the value.
    Const,
    // The unit type `()`.
    Unit,
    // The never type `!`.
    Never,
    // A failed resolution (`error`); never reaches codegen.
    Error,
    // An opaque function value with no signature.
    Function,
    // A function signature: `parts[0..n-1]` are the parameters and
    // `parts[n]` is the return type.
    Func,
    // A type parameter of the item the symbol belongs to; `count` is
    // its index.
    Param,
  };
  Kind kind = Kind::Prim;
  // A Func decoded from a `c` marker names a C calling convention.
  bool c_convention = false;
  std::string spelling;
  // Ref, MutRef, RawPtr, and RawMutPtr: the pointee. Array: the
  // element.
  std::vector<DecodedType> parts;
  // Array length, pointer width in bits, or a const argument's value.
  u64 count = 0;
  // Nominal: its module path segments, then its type arguments.
  std::vector<std::string> path;
  std::vector<DecodedType> args;
};

struct Demangled {
  Signature::Kind kind = Signature::Kind::Foreign;
  std::vector<std::string> path;
  std::string name;
  std::vector<DecodedType> generics;
  // The owner an associated function or a method was encoded with.
  DecodedType owner;
  bool has_owner = false;
};

// Encodes a signature. Deterministic: the same signature always yields
// the same string, independent of the order items were lowered in.
std::string mangle(const Signature& signature,
                   const ir::Storage& types,
                   const ir::SymbolTable& strings);

// Encodes a runtime symbol: the panic handler, the allocator, the
// syscall shim, the process accessors, the backtrace tables. The kind
// byte distinguishes these from source symbols by construction, and
// they carry no type information, so the decoder reports the path and
// name only. '::'-separated, last segment is the item name, e.g.
// runtime_symbol("sys::write") or runtime_symbol("panic").
std::string runtime_symbol(std::string_view path);

// The item a runtime symbol names, spelled `path::name` (`name` alone
// at the root), or nothing when `text` is not a runtime symbol. The
// runtime registries key their entries by the item.
std::optional<std::string> runtime_symbol_item(std::string_view text);

// Recovers a signature. A symbol that is truncated, carries an
// unknown version, or is not Alcy's becomes a structured error
// rather than a partial decode.
enum class DemangleError : u8 {
  // Missing the alcy prefix: not our symbol.
  NotAlcySymbol,
  // The version byte disagrees with this decoder.
  UnknownVersion,
  // Truncated or undecodable body, including trailing bytes.
  Malformed,
};

base::Result<Demangled, DemangleError> demangle(std::string_view text);

// Renders a decoded type in source spelling, for diagnostics.
std::string display(const DecodedType& type);

}  // namespace symbol
