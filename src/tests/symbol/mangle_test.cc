// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "symbol/mangle.h"

#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "doctest/doctest.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "ir/common.h"
#include "ir/seq_builder.h"
#include "ir/storage.h"
#include "ir/storage_builder.h"
#include "ir/symbol_table.h"
#include "ir/type.h"

namespace {

using ir::StorageBuilder;
using ir::TypeIdx;
using ir::TypeTag;

// A storage with a few shapes to name, and an interner for their names.
struct Fixture {
  StorageBuilder builder;
  // The interner's map needs a power-of-two initial capacity.
  ir::SymbolTable strings{16};
  TypeIdx i32 = builder.primitive(TypeTag::I32);
  TypeIdx u8 = builder.primitive(TypeTag::U8);
  TypeIdx str = builder.primitive(TypeTag::Str);
  TypeIdx mut_u8 = builder.reference_type(u8, true);
  TypeIdx ref_str = builder.reference_type(str, false);
  TypeIdx arr = builder.array_type(i32, 4);

  // `Pair<A, B>` with the given arguments, interned per argument pair.
  TypeIdx pair(TypeIdx a, TypeIdx b) {
    ir::TypeSeq fields;
    fields.push(builder.ref_type(a));
    fields.push(builder.ref_type(b));
    ir::TypeSeq params;
    params.push(builder.ref_type(a));
    params.push(builder.ref_type(b));
    return builder.struct_type(strings.intern("Pair"), fields.finish(),
                               params.finish());
  }

  ir::Storage build() { return std::move(builder).build().unwrap().unwrap(); }
};

symbol::Signature signature(std::string path,
                            std::string name,
                            symbol::Signature::Kind kind) {
  symbol::Signature out;
  out.path = std::move(path);
  out.name = std::move(name);
  out.kind = kind;
  return out;
}

}  // namespace

TEST_CASE("Mangle distinguishes signatures that share a source name") {
  Fixture f;
  symbol::Signature free_fn =
      signature("", "free", symbol::Signature::Kind::Free);
  symbol::Signature method =
      signature("", "free", symbol::Signature::Kind::Method);
  method.owner = f.i32;
  symbol::Signature assoc =
      signature("", "free", symbol::Signature::Kind::Assoc);
  assoc.owner = f.str;
  symbol::Signature in_core =
      signature("core", "free", symbol::Signature::Kind::Free);
  const ir::Storage types = f.build();
  const std::string a = symbol::mangle(free_fn, types, f.strings);
  const std::string b = symbol::mangle(method, types, f.strings);
  const std::string c = symbol::mangle(assoc, types, f.strings);
  const std::string d = symbol::mangle(in_core, types, f.strings);
  CHECK(a != b);
  CHECK(a != c);
  CHECK(a != d);
  CHECK(b != c);
  // The prefix and version are what keep a source name away from a C
  // symbol.
  CHECK(a.starts_with("_A1"));
}

TEST_CASE("Mangle carries a type parameter") {
  // A body that has not been specialized names its parameters, and a
  // symbol that carries one decodes back.
  Fixture f;
  const TypeIdx param = f.builder.param_type(0);
  symbol::Signature sig = signature("m", "get", symbol::Signature::Kind::Free);
  sig.generics = {param};
  const ir::Storage types = f.build();
  const std::string encoded = symbol::mangle(sig, types, f.strings);
  base::Result<symbol::Demangled, symbol::DemangleError> decoded =
      symbol::demangle(encoded);
  CHECK(decoded.is_ok());
  if (decoded.is_err()) {
    return;
  }
  const symbol::Demangled back = std::move(decoded).unwrap();
  CHECK(back.generics.size() == 1);
  if (back.generics.size() == 1) {
    CHECK(back.generics[0].kind == symbol::DecodedType::Kind::Param);
    CHECK(back.generics[0].count == 0);
    CHECK(symbol::display(back.generics[0]) == "T0");
  }
}

TEST_CASE("Mangle distinguishes two owners that share a member name") {
  // A method is identified by the nominal it is declared on as well as
  // by its name, so two impls of one module cannot collide.
  Fixture f;
  const TypeIdx pair = f.pair(f.i32, f.str);
  symbol::Signature a =
      signature("m", "total", symbol::Signature::Kind::Method);
  a.owner = pair;
  symbol::Signature b =
      signature("m", "total", symbol::Signature::Kind::Method);
  b.owner = f.str;
  const ir::Storage types = f.build();
  CHECK(symbol::mangle(a, types, f.strings) !=
        symbol::mangle(b, types, f.strings));
}

TEST_CASE("Mangle distinguishes instantiations of one item") {
  Fixture f;
  const TypeIdx over_i32 = f.pair(f.i32, f.str);
  const TypeIdx over_u8 = f.pair(f.u8, f.str);
  symbol::Signature a = signature("m", "get", symbol::Signature::Kind::Method);
  a.owner = f.i32;
  a.generics = {over_i32};
  symbol::Signature b = signature("m", "get", symbol::Signature::Kind::Method);
  b.owner = f.i32;
  b.generics = {over_u8};
  const ir::Storage types = f.build();
  CHECK(symbol::mangle(a, types, f.strings) !=
        symbol::mangle(b, types, f.strings));
}

TEST_CASE("Demangle refuses a length that swallows its payload") {
  // Every payload a length prefixes is an identifier the lexer's own
  // rule spelled, which never opens with a digit; a body where the run
  // runs into one is not a symbol this encoder wrote, and the reads
  // after it fail rather than decode to something else.
  // `4` + `1abc`, read as a bare run, claims forty-one bytes.
  CHECK(symbol::demangle("_A1f.41abc").is_err());
  CHECK(symbol::demangle("_A1f.1:abc").is_err());
  // An empty segment mid-list is the same class of body.
  CHECK(symbol::demangle("_A1f1a01b.").is_err());
}

TEST_CASE("Mangle round-trips identifier shapes the lexer can spell") {
  // The underscore the identifier rule admits, digits inside a name,
  // and the non-ASCII scalars UAX #31 grants: none opens with a digit,
  // so a bare run reads each back.
  Fixture f;
  const ir::Storage types = f.build();
  const std::string_view names[] = {"_x", "x2", "x_2",
                                    "\xE5\xA4\x89\xE6\x95\xB0"};
  for (const std::string_view name : names) {
    const symbol::Signature original =
        signature("a::b", std::string(name), symbol::Signature::Kind::Free);
    const std::string encoded = symbol::mangle(original, types, f.strings);
    base::Result<symbol::Demangled, symbol::DemangleError> decoded =
        symbol::demangle(encoded);
    CHECK(decoded.is_ok());
    if (decoded.is_err()) {
      continue;
    }
    const symbol::Demangled back = std::move(decoded).unwrap();
    CHECK(back.name == std::string(name));
    CHECK(back.path.size() == 2);
  }
}

TEST_CASE("Mangle is deterministic") {
  Fixture f;
  symbol::Signature sig =
      signature("a::b", "run", symbol::Signature::Kind::Free);
  sig.generics = {f.pair(f.i32, f.arr), f.mut_u8, f.ref_str};
  const ir::Storage types = f.build();
  const std::string first = symbol::mangle(sig, types, f.strings);
  for (i32 i = 0; i < 4; ++i) {
    CHECK(symbol::mangle(sig, types, f.strings) == first);
  }
}

TEST_CASE("Mangle splits a module path into segments") {
  Fixture f;
  symbol::Signature nested =
      signature("a::b::c", "f", symbol::Signature::Kind::Free);
  const ir::Storage types = f.build();
  const std::string encoded = symbol::mangle(nested, types, f.strings);
  base::Result<symbol::Demangled, symbol::DemangleError> decoded =
      symbol::demangle(encoded);
  CHECK(decoded.is_ok());
  if (decoded.is_err()) {
    return;
  }
  symbol::Demangled out = std::move(decoded).unwrap();
  CHECK(out.path.size() == 3);
  CHECK(out.path[0] == "a");
  CHECK(out.path[1] == "b");
  CHECK(out.path[2] == "c");
  CHECK(out.name == "f");
}

TEST_CASE("Mangle leaves a foreign name alone") {
  Fixture f;
  symbol::Signature foreign;
  foreign.name = "alcy_alloc";
  foreign.kind = symbol::Signature::Kind::Foreign;
  const ir::Storage types = f.build();
  // A foreign signature encodes as its own name, so a C entry point is
  // never rewritten.
  CHECK(symbol::mangle(foreign, types, f.strings) == "alcy_alloc");
}

TEST_CASE("Mangle keeps const arguments distinct") {
  Fixture f;
  const TypeIdx four = f.builder.const_type(4);
  const TypeIdx eight = f.builder.const_type(8);
  symbol::Signature a = signature("m", "get", symbol::Signature::Kind::Free);
  a.generics = {four};
  symbol::Signature b = signature("m", "get", symbol::Signature::Kind::Free);
  b.generics = {eight};
  const ir::Storage types = f.build();

  // The value is part of the instantiation's identity: one symbol for
  // both arguments would name two definitions alike.
  CHECK(symbol::mangle(a, types, f.strings) !=
        symbol::mangle(b, types, f.strings));

  base::Result<symbol::Demangled, symbol::DemangleError> decoded =
      symbol::demangle(symbol::mangle(a, types, f.strings));
  CHECK(decoded.is_ok());
  if (decoded.is_err()) {
    return;
  }
  const symbol::Demangled back = std::move(decoded).unwrap();
  CHECK(back.generics.size() == 1);
  if (back.generics.size() == 1) {
    CHECK(back.generics[0].kind == symbol::DecodedType::Kind::Const);
    CHECK(back.generics[0].count == 4);
    CHECK(symbol::display(back.generics[0]) == "4");
  }
}

TEST_CASE("Mangle keeps non-value types apart") {
  // Void, Never, Error, Function, and Func are not parameter values, but
  // they are legal generic arguments, and every one of them used to
  // encode as `str`. Two instantiations of one item then shared a
  // symbol, so one definition silently overwrote the other.
  Fixture f;
  const TypeIdx void_ty = f.builder.primitive(TypeTag::Void);
  const TypeIdx never = f.builder.never_type();
  const TypeIdx error = f.builder.error_type();
  const TypeIdx function = f.builder.primitive(TypeTag::Function);
  ir::TypeSeq params;
  params.push(f.builder.ref_type(f.i32));
  const TypeIdx func = f.builder.func_type(params.finish(), f.i32);
  const ir::Storage types = f.build();

  struct Case {
    TypeIdx type;
    symbol::DecodedType::Kind kind;
    std::string_view text;
  };
  const Case cases[] = {
      {void_ty, symbol::DecodedType::Kind::Unit, "()"},
      {never, symbol::DecodedType::Kind::Never, "!"},
      {error, symbol::DecodedType::Kind::Error, "error"},
      {function, symbol::DecodedType::Kind::Function, "fn"},
      {func, symbol::DecodedType::Kind::Func, "fn(i32) -> i32"},
      {f.str, symbol::DecodedType::Kind::Str, "str"},
  };
  std::set<std::string> seen;
  for (const Case& one : cases) {
    symbol::Signature sig = signature("m", "id", symbol::Signature::Kind::Free);
    sig.generics = {one.type};
    const std::string encoded = symbol::mangle(sig, types, f.strings);
    INFO("display: " << one.text);
    CHECK(seen.insert(encoded).second);

    base::Result<symbol::Demangled, symbol::DemangleError> decoded =
        symbol::demangle(encoded);
    CHECK(decoded.is_ok());
    if (decoded.is_err()) {
      continue;
    }
    const symbol::Demangled back = std::move(decoded).unwrap();
    CHECK(back.generics.size() == 1);
    if (back.generics.size() == 1) {
      CHECK(back.generics[0].kind == one.kind);
      CHECK(symbol::display(back.generics[0]) == one.text);
    }
  }
}

TEST_CASE("Demangle recovers a signature") {
  Fixture f;
  symbol::Signature sig =
      signature("core::util", "parse", symbol::Signature::Kind::Method);
  sig.owner = f.pair(f.i32, f.arr);
  sig.generics = {f.pair(f.i32, f.arr), f.mut_u8};
  const ir::Storage types = f.build();
  const std::string encoded = symbol::mangle(sig, types, f.strings);

  base::Result<symbol::Demangled, symbol::DemangleError> decoded =
      symbol::demangle(encoded);
  CHECK(decoded.is_ok());
  if (decoded.is_err()) {
    return;
  }
  symbol::Demangled out = std::move(decoded).unwrap();
  CHECK(out.kind == symbol::Signature::Kind::Method);
  CHECK(out.path.size() == 2);
  CHECK(out.path[0] == "core");
  CHECK(out.path[1] == "util");
  CHECK(out.name == "parse");
  CHECK(out.has_owner);
  CHECK(out.owner.kind == symbol::DecodedType::Kind::Nominal);
  CHECK(out.generics.size() == 2);
  CHECK(out.generics[0].kind == symbol::DecodedType::Kind::Nominal);
  CHECK(out.generics[0].path.size() == 1);
  CHECK(out.generics[0].path[0] == "Pair");
  CHECK(out.generics[0].args.size() == 2);
  CHECK(out.generics[0].args[0].spelling == "i32");
  CHECK(out.generics[0].args[1].kind == symbol::DecodedType::Kind::Array);
  CHECK(out.generics[0].args[1].count == 4);
  CHECK(out.generics[1].kind == symbol::DecodedType::Kind::MutRef);
  CHECK(symbol::display(out.generics[1]) == "&mut u8");
}

TEST_CASE("Mangle separates raw pointer kinds") {
  Fixture f;
  const TypeIdx raw_i32 = f.builder.raw_pointer_type(f.i32, false);
  const TypeIdx raw_mut_i32 = f.builder.raw_pointer_type(f.i32, true);
  symbol::Signature shared =
      signature("m", "read", symbol::Signature::Kind::Free);
  shared.generics = {raw_i32};
  symbol::Signature exclusive =
      signature("m", "read", symbol::Signature::Kind::Free);
  exclusive.generics = {raw_mut_i32};
  const ir::Storage types = f.build();
  CHECK(symbol::mangle(shared, types, f.strings) !=
        symbol::mangle(exclusive, types, f.strings));
}

TEST_CASE("Demangle recovers raw pointer types") {
  Fixture f;
  const TypeIdx raw_mut_u8 = f.builder.raw_pointer_type(f.u8, true);
  const TypeIdx raw_str = f.builder.raw_pointer_type(f.str, false);
  symbol::Signature sig = signature("m", "send", symbol::Signature::Kind::Free);
  sig.generics = {raw_mut_u8, raw_str};
  const ir::Storage types = f.build();
  const std::string encoded = symbol::mangle(sig, types, f.strings);

  base::Result<symbol::Demangled, symbol::DemangleError> decoded =
      symbol::demangle(encoded);
  CHECK(decoded.is_ok());
  if (decoded.is_err()) {
    return;
  }
  symbol::Demangled out = std::move(decoded).unwrap();
  CHECK(out.generics.size() == 2);
  CHECK(out.generics[0].kind == symbol::DecodedType::Kind::RawMutPtr);
  CHECK(symbol::display(out.generics[0]) == "*mut u8");
  CHECK(out.generics[1].kind == symbol::DecodedType::Kind::RawPtr);
  CHECK(symbol::display(out.generics[1]) == "*str");
}

TEST_CASE("Demangle follows a type nested within the language's budget") {
  Fixture f;
  symbol::Signature sig = signature("m", "id", symbol::Signature::Kind::Free);
  sig.generics = {f.i32};
  const ir::Storage types = f.build();
  std::string encoded = symbol::mangle(sig, types, f.strings);
  // The one type tag becomes a chain of references the compiler could
  // produce: the decoder's budget is the language's own, so it follows.
  const std::string tail(1, encoded.back());
  encoded.replace(encoded.size() - 1, 1, std::string(200, 'r') + tail);
  CHECK(symbol::demangle(encoded).is_ok());
}

TEST_CASE("Demangle refuses a type nested past the language's budget") {
  Fixture f;
  symbol::Signature sig = signature("m", "id", symbol::Signature::Kind::Free);
  sig.generics = {f.i32};
  const ir::Storage types = f.build();
  std::string encoded = symbol::mangle(sig, types, f.strings);
  // A hostile symbol stops at the budget rather than exhausting the
  // stack.
  const std::string tail(1, encoded.back());
  encoded.replace(encoded.size() - 1, 1, std::string(300, 'r') + tail);
  CHECK(symbol::demangle(encoded).is_err());
}

TEST_CASE("Demangle rejects what it does not understand") {
  // Not ours.
  CHECK(symbol::demangle("free").is_err());
  CHECK(symbol::demangle("alcy_main").is_err());
  // Ours, but an unknown version.
  CHECK(symbol::demangle("_A9f03free").is_err());
  // Unknown kind.
  CHECK(symbol::demangle("_A1z03free").is_err());
  // Truncated: the name claims more bytes than remain.
  CHECK(symbol::demangle("_A1f09free").is_err());
  // Truncated inside a type argument.
  CHECK(symbol::demangle("_A1f03free4core").is_err());
  // Trailing bytes mean the encoding and the decoder disagree.
  CHECK(symbol::demangle("_A1f03free!!").is_err());
  // A count larger than what is left cannot be honest.
  CHECK(symbol::demangle("_A1f03free99i").is_err());
}

TEST_CASE("Display renders source spelling") {
  symbol::DecodedType ref;
  ref.kind = symbol::DecodedType::Kind::Ref;
  ref.parts.resize(1);
  ref.parts[0].kind = symbol::DecodedType::Kind::Prim;
  ref.parts[0].spelling = "str";
  CHECK(symbol::display(ref) == "&str");

  symbol::DecodedType tuple;
  tuple.kind = symbol::DecodedType::Kind::Tuple;
  tuple.parts.resize(2);
  tuple.parts[0].kind = symbol::DecodedType::Kind::Str;
  tuple.parts[1].kind = symbol::DecodedType::Kind::Prim;
  tuple.parts[1].spelling = "bool";
  CHECK(symbol::display(tuple) == "(str,bool)");
}

TEST_CASE("Runtime symbols round-trip through the r kind") {
  const std::string sys_write = symbol::runtime_symbol("sys::write");
  CHECK(sys_write == "_A1r3sys.5write");
  const std::string panic = symbol::runtime_symbol("panic");
  CHECK(panic == "_A1r.5panic");

  base::Result<symbol::Demangled, symbol::DemangleError> decoded =
      symbol::demangle(sys_write);
  CHECK(decoded.is_ok());
  if (decoded.is_err()) {
    return;
  }
  const symbol::Demangled out = std::move(decoded).unwrap();
  CHECK(out.kind == symbol::Signature::Kind::Runtime);
  CHECK(out.path == std::vector<std::string>{"sys"});
  CHECK(out.name == "write");
  CHECK(out.generics.empty());
  CHECK(!out.has_owner);

  base::Result<symbol::Demangled, symbol::DemangleError> root =
      symbol::demangle(panic);
  CHECK(root.is_ok());
  if (root.is_err()) {
    return;
  }
  CHECK(std::move(root).unwrap().path.empty());
}

TEST_CASE("Runtime symbols carry no trailing data") {
  // A type argument after a runtime name is not a runtime symbol.
  CHECK(symbol::demangle("_A1r.5panic1b").is_err());
  CHECK(symbol::demangle("_A1r3sys.5write0").is_err());
  // The runtime kind never collides with a source kind of the same
  // bytes: the decoder reads the kind, not the shape.
  const std::string source =
      symbol::mangle(signature("sys", "write", symbol::Signature::Kind::Free),
                     Fixture{}.build(), Fixture{}.strings);
  CHECK(source != symbol::runtime_symbol("sys::write"));
}
