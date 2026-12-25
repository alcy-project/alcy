// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "symbol/mangle.h"

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/nesting.h"
#include "debug/dcheck.h"
#include "fpag/base/limits.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "ir/common.h"
#include "ir/storage.h"
#include "ir/symbol_table.h"
#include "ir/type.h"

namespace symbol {

namespace {

// The encoded form. Every symbol starts with `_A` and a format version,
// so a decoder rejects what it does not understand instead of guessing.
//
//   symbol   = "_A" version kind seglist name generics
//   kind     = "f" | "a" | "m"
//   seglist  = { segment } "."
//   segment  = DIGITS name            DIGITS is the byte length of name
//   name     = DIGITS name
//   generics = { type }
//   type     = prim | "z" | "p" | "o" | "x" | "e" | "k"
//            | "v" type
//            | "r" type | "w" type
//            | "P" type | "M" type
//            | "y" DIGITS type
//            | "u" DIGITS { type }
//            | "n" seglist DIGITS { type }
//            | "g" DIGITS { type } type
//            | "c" LENGTH
//   prim     = one character from the table below
//
// A list of segments ends at a ".", because the item that follows a
// segment list is itself length-prefixed and would otherwise be read as
// one more segment. A list of types ends where a type tag or the end of
// the string appears. Tuples and nominals carry explicit counts instead.
constexpr std::string_view PREFIX = "_A";
// No symbols are in circulation yet, so the version stays 1: the only
// symbols that exist are the ones this build writes.
constexpr std::string_view VERSION = "1";
// Ends a list of length-prefixed segments.
constexpr char LIST_END = '.';
// Ends a length. Without it a length is only delimited by the first
// non-digit byte, so a name beginning with a digit is read as part of
// the length: `1abc` is four bytes, encodes as `4` + `1abc`, and a
// reader greedily takes `41` and runs off the end. Terminating every
// length keeps the decoding unambiguous for any byte a name can hold,
// not just for the identifiers this compiler happens to produce.
constexpr char LENGTH_END = ':';

// Primitives, one character each. The letters are chosen to be
// memorable; `display` turns them back into source spelling, which is
// why the encoding itself does not have to be readable.
constexpr char TAG_BOOL = 'b';
constexpr char TAG_I8 = 'h';
constexpr char TAG_I16 = 'H';
constexpr char TAG_I32 = 'i';
constexpr char TAG_I64 = 'I';
constexpr char TAG_U8 = 't';
constexpr char TAG_U16 = 'T';
constexpr char TAG_U32 = 'U';
constexpr char TAG_U64 = 'L';
constexpr char TAG_F32 = 'f';
constexpr char TAG_F64 = 'F';
constexpr char TAG_ISIZE = 'V';
constexpr char TAG_USIZE = 'W';
constexpr char TAG_STR = 'z';
constexpr char TAG_CHAR = 'j';
constexpr char TAG_RUNE = 'J';
constexpr char TAG_PTR = 'p';
constexpr char TAG_REF = 'r';
constexpr char TAG_MUT_REF = 'w';
constexpr char TAG_RAW_PTR = 'P';
constexpr char TAG_RAW_MUT_PTR = 'M';
constexpr char TAG_ARRAY = 'y';
constexpr char TAG_SLICE = 'v';
constexpr char TAG_TUPLE = 'u';
constexpr char TAG_NOMINAL = 'n';
// A compile-time value argument; its LENGTH is the value itself.
constexpr char TAG_CONST = 'c';
// Types that are not values of a primitive kind, each kept apart so no
// two of them encode alike: the unit `()`, the never `!`, the failed
// resolution `error`, an opaque function value, and a function
// signature (its parameter count, parameters, then return type).
constexpr char TAG_VOID = 'o';
constexpr char TAG_NEVER = 'x';
constexpr char TAG_ERROR = 'e';
constexpr char TAG_FUNCTION = 'k';
constexpr char TAG_FUNC = 'g';
// A type parameter: the index of the parameter in the item the symbol
// belongs to, which is a de Bruijn index into that item's own.
constexpr char TAG_PARAM = 'D';

struct Primitive {
  char tag;
  std::string_view spelling;
};

constexpr Primitive PRIMITIVES[] = {
    {TAG_BOOL, "bool"},   {TAG_I8, "i8"},   {TAG_I16, "i16"},
    {TAG_I32, "i32"},     {TAG_I64, "i64"}, {TAG_U8, "u8"},
    {TAG_U16, "u16"},     {TAG_U32, "u32"}, {TAG_U64, "u64"},
    {TAG_F32, "f32"},     {TAG_F64, "f64"}, {TAG_ISIZE, "isize"},
    {TAG_USIZE, "usize"},
};

std::string_view primitive_spelling(char tag) {
  for (const Primitive& primitive : PRIMITIVES) {
    if (primitive.tag == tag) {
      return primitive.spelling;
    }
  }
  return {};
}

char primitive_tag(ir::TypeTag tag) {
  switch (tag) {
    case ir::TypeTag::I1: return TAG_BOOL;
    case ir::TypeTag::I8: return TAG_I8;
    case ir::TypeTag::I16: return TAG_I16;
    case ir::TypeTag::I32: return TAG_I32;
    case ir::TypeTag::I64: return TAG_I64;
    case ir::TypeTag::U8: return TAG_U8;
    case ir::TypeTag::U16: return TAG_U16;
    case ir::TypeTag::U32: return TAG_U32;
    case ir::TypeTag::U64: return TAG_U64;
    case ir::TypeTag::F32: return TAG_F32;
    case ir::TypeTag::F64: return TAG_F64;
    case ir::TypeTag::Isize: return TAG_ISIZE;
    case ir::TypeTag::Usize: return TAG_USIZE;
    case ir::TypeTag::Char: return TAG_CHAR;
    case ir::TypeTag::Rune: return TAG_RUNE;
    default: return '\0';
  }
}

char kind_tag(Signature::Kind kind) {
  switch (kind) {
    case Signature::Kind::Free: return 'f';
    case Signature::Kind::Assoc: return 'a';
    case Signature::Kind::Method: return 'm';
    case Signature::Kind::Runtime: return 'r';
    case Signature::Kind::Foreign: return '\0';
  }
  return '\0';
}

void append_u64(std::string& out, u64 value) {
  char digits[20];
  u32 count = 0;
  do {
    digits[count++] = static_cast<char>('0' + value % 10);
    value /= 10;
  } while (value != 0);
  while (count > 0) {
    out.push_back(digits[--count]);
  }
}

// A length and its terminator. Every length goes through here, so the
// "a length ends at LENGTH_END" rule holds by construction rather than
// per call site.
void append_length(std::string& out, u64 value) {
  append_u64(out, value);
  out.push_back(LENGTH_END);
}

// A module path arrives as one `::`-separated string, matching how the
// module tree spells it. Every segment is length-prefixed, including an
// empty one, so the encoding stays injective: dropping empties would
// map `a::::b` and `a::b` to the same bytes.
void append_path(std::string& out, std::string_view path) {
  constexpr std::string_view SEPARATOR = "::";
  usize start = 0;
  while (start <= path.size()) {
    const usize split = path.find(SEPARATOR, start);
    const std::string_view segment = split == std::string_view::npos
                                         ? path.substr(start)
                                         : path.substr(start, split - start);
    append_length(out, segment.size());
    out.append(segment);
    if (split == std::string_view::npos) {
      break;
    }
    start = split + SEPARATOR.size();
  }
  out.push_back(LIST_END);
}

// The runtime kind encodes its module path the same way, except that an
// empty path is zero segments rather than one empty one. A runtime item
// at the root (the panic handler) is the common case.
void append_runtime_path(std::string& out, std::string_view path) {
  usize start = 0;
  if (!path.empty()) {
    while (true) {
      const usize split = path.find("::", start);
      const std::string_view segment = split == std::string_view::npos
                                           ? path.substr(start)
                                           : path.substr(start, split - start);
      DCHECK(!segment.empty());
      append_length(out, segment.size());
      out.append(segment);
      if (split == std::string_view::npos) {
        break;
      }
      start = split + 2;
    }
  }
  out.push_back(LIST_END);
}

class Encoder {
 public:
  Encoder(const ir::Storage& types,
          const ir::SymbolTable& strings,
          std::string& out)
      : types_(types), strings_(strings), out_(out) {}

  void encode_type(ir::TypeIdx type) {
    const ir::TypeNode& node = types_.types()[type.idx];
    if (const char tag = primitive_tag(node.tag); tag != '\0') {
      out_.push_back(tag);
      return;
    }
    switch (node.tag) {
      // Encoded by primitive_tag above; listed so the switch stays
      // exhaustive and a new tag fails the build instead of silently
      // sharing another type's encoding.
      case ir::TypeTag::I1:
      case ir::TypeTag::I8:
      case ir::TypeTag::I16:
      case ir::TypeTag::I32:
      case ir::TypeTag::I64:
      case ir::TypeTag::U8:
      case ir::TypeTag::U16:
      case ir::TypeTag::U32:
      case ir::TypeTag::U64:
      case ir::TypeTag::Isize:
      case ir::TypeTag::Usize:
      case ir::TypeTag::F32:
      case ir::TypeTag::F64:
      case ir::TypeTag::Char:
      case ir::TypeTag::Rune: break;
      case ir::TypeTag::Str: out_.push_back(TAG_STR); return;
      case ir::TypeTag::Ref:
        out_.push_back(TAG_REF);
        encode_type(pointee(node));
        return;
      case ir::TypeTag::MutRef:
        out_.push_back(TAG_MUT_REF);
        encode_type(pointee(node));
        return;
      case ir::TypeTag::RawPtr:
        out_.push_back(TAG_RAW_PTR);
        encode_type(pointee(node));
        return;
      case ir::TypeTag::RawMutPtr:
        out_.push_back(TAG_RAW_MUT_PTR);
        encode_type(pointee(node));
        return;
      case ir::TypeTag::Ptr: out_.push_back(TAG_PTR); return;
      case ir::TypeTag::Slice: {
        const ir::SliceType& slice = types_.slice_types()[node.as_slice()];
        out_.push_back(TAG_SLICE);
        encode_type(slice.element);
        return;
      }
      case ir::TypeTag::Array: {
        const ir::ArrayType& array = types_.array_types()[node.as_array()];
        out_.push_back(TAG_ARRAY);
        append_length(out_, array.count);
        encode_type(array.element);
        return;
      }
      case ir::TypeTag::Const: {
        const ir::ConstType& konst = types_.const_types()[node.as_const()];
        out_.push_back(TAG_CONST);
        append_length(out_, konst.value);
        return;
      }
      case ir::TypeTag::Tuple: {
        const ir::TypeIdxRange elements =
            types_.tuple_types()[node.as_tuple()].elements;
        out_.push_back(TAG_TUPLE);
        append_length(out_, elements.size());
        for (const ir::TypeIdx element : elements) {
          encode_type(element);
        }
        return;
      }
      case ir::TypeTag::Struct:
      case ir::TypeTag::Enum: encode_nominal(node); return;
      case ir::TypeTag::Param: {
        out_.push_back(TAG_PARAM);
        append_length(out_, node.as_param().value);
        return;
      }
      case ir::TypeTag::Void: out_.push_back(TAG_VOID); return;
      case ir::TypeTag::Never: out_.push_back(TAG_NEVER); return;
      case ir::TypeTag::Error: out_.push_back(TAG_ERROR); return;
      case ir::TypeTag::Function: out_.push_back(TAG_FUNCTION); return;
      case ir::TypeTag::Func: {
        const ir::FuncType& func = types_.func_types()[node.as_func()];
        out_.push_back(TAG_FUNC);
        // The convention distinguishes a C code pointer from an alcy
        // closure pair without a second tag. The letter is not a digit,
        // so the decoder tells it from the parameter count.
        out_.push_back(func.convention == ir::CallingConvention::C ? 'c' : 'a');
        append_length(out_, func.params.size());
        for (const ir::TypeIdx param : func.params) {
          encode_type(param);
        }
        encode_type(func.ret);
        return;
      }
    }
  }

 private:
  void encode_nominal(const ir::TypeNode& node) {
    out_.push_back(TAG_NOMINAL);
    std::string_view name;
    ir::TypeIdxRange params;
    if (node.tag == ir::TypeTag::Struct) {
      const ir::StructType& shape = types_.struct_types()[node.as_struct()];
      name = strings_.get(shape.name);
      params = shape.params;
    } else {
      const ir::EnumType& shape = types_.enum_types()[node.as_enum()];
      name = strings_.get(shape.name);
      params = shape.params;
    }
    append_path(out_, name);
    append_length(out_, params.size());
    for (const ir::TypeIdx param : params) {
      encode_type(param);
    }
  }

  ir::TypeIdx pointee(const ir::TypeNode& node) const {
    return types_.ref_types()[node.as_ref()].pointee;
  }

  const ir::Storage& types_;
  const ir::SymbolTable& strings_;
  std::string& out_;
};

// A cursor over an encoded symbol. Every read either advances past a
// well-formed item or reports failure, so a truncated or foreign symbol
// cannot be mistaken for a valid one.
class Decoder {
 public:
  explicit Decoder(std::string_view text) : text_(text) {}

  bool at_end() const { return at_ >= text_.size(); }
  char peek() const { return at_ < text_.size() ? text_[at_] : '\0'; }

  bool read_char(char& out) {
    if (at_end()) {
      return false;
    }
    out = text_[at_++];
    return true;
  }

  // Reads a length and its terminator. The terminator is what makes the
  // field self-delimiting; see LENGTH_END.
  bool read_length(u64& out) {
    char end = '\0';
    return read_u64(out) && read_char(end) && end == LENGTH_END;
  }

  bool read_u64(u64& out) {
    const usize start = at_;
    u64 value = 0;
    while (!at_end() && text_[at_] >= '0' && text_[at_] <= '9') {
      const u64 digit = static_cast<u64>(text_[at_] - '0');
      if (value > (U64_MAX - digit) / 10) {
        return false;
      }
      value = value * 10 + digit;
      ++at_;
    }
    if (at_ == start) {
      return false;
    }
    out = value;
    return true;
  }

  bool read_name(std::string& out) {
    u64 length = 0;
    if (!read_length(length) || text_.size() - at_ < length) {
      return false;
    }
    out.assign(text_.substr(at_, length));
    at_ += length;
    return true;
  }

  // A list of segments ends at the terminator, which is required so a
  // following length-prefixed item is not read as one more segment.
  bool read_segments(std::vector<std::string>& out) {
    out.clear();
    while (!at_end() && peek() != LIST_END) {
      std::string segment;
      if (!read_name(segment)) {
        return false;
      }
      out.push_back(std::move(segment));
    }
    char end = '\0';
    return read_char(end) && end == LIST_END;
  }

  // A list of types ends at the end of the symbol or at the first
  // byte that cannot begin a type, which is any digit: a length or a
  // count. Callers that must know where the list stops regardless of
  // what follows read an explicit count instead.
  bool type_list_ended() const {
    return at_end() || (peek() >= '0' && peek() <= '9');
  }

  bool decode_type(DecodedType& out) {
    // A type constructor nests, so the decoder recurses; a hostile
    // symbol stops at the language's own nesting budget rather than
    // exhausting the stack.
    if (nesting_.exhausted()) {
      return false;
    }
    base::NestingScope scope(nesting_);
    return decode_type_inner(out);
  }

  bool decode_type_inner(DecodedType& out) {
    char tag = '\0';
    if (!read_char(tag)) {
      return false;
    }
    if (const std::string_view spelling = primitive_spelling(tag);
        !spelling.empty()) {
      out.kind = DecodedType::Kind::Prim;
      out.spelling.assign(spelling);
      return true;
    }
    switch (tag) {
      case TAG_STR: out.kind = DecodedType::Kind::Str; return true;
      case TAG_SLICE: {
        out.kind = DecodedType::Kind::Slice;
        out.parts.resize(1);
        return decode_type(out.parts[0]);
      }
      case TAG_PTR: out.kind = DecodedType::Kind::Ptr; return true;
      case TAG_REF:
      case TAG_MUT_REF:
      case TAG_RAW_PTR:
      case TAG_RAW_MUT_PTR: {
        switch (tag) {
          case TAG_REF: out.kind = DecodedType::Kind::Ref; break;
          case TAG_MUT_REF: out.kind = DecodedType::Kind::MutRef; break;
          case TAG_RAW_PTR: out.kind = DecodedType::Kind::RawPtr; break;
          default: out.kind = DecodedType::Kind::RawMutPtr; break;
        }
        out.parts.resize(1);
        return decode_type(out.parts[0]);
      }
      case TAG_ARRAY: {
        out.kind = DecodedType::Kind::Array;
        if (!read_length(out.count)) {
          return false;
        }
        out.parts.resize(1);
        return decode_type(out.parts[0]);
      }
      case TAG_CONST: {
        out.kind = DecodedType::Kind::Const;
        return read_length(out.count);
      }
      case TAG_PARAM: {
        out.kind = DecodedType::Kind::Param;
        return read_length(out.count);
      }
      case TAG_VOID: out.kind = DecodedType::Kind::Unit; return true;
      case TAG_NEVER: out.kind = DecodedType::Kind::Never; return true;
      case TAG_ERROR: out.kind = DecodedType::Kind::Error; return true;
      case TAG_FUNCTION: out.kind = DecodedType::Kind::Function; return true;
      case TAG_FUNC: {
        out.kind = DecodedType::Kind::Func;
        char convention = '\0';
        if (!read_char(convention)) {
          return false;
        }
        if (convention != 'a' && convention != 'c') {
          return false;
        }
        out.c_convention = convention == 'c';
        u64 count = 0;
        if (!read_length(count) || !plausible_count(count)) {
          return false;
        }
        // The return type is one more part after the parameters.
        out.parts.resize(count + 1);
        for (u64 i = 0; i < count; ++i) {
          if (!decode_type(out.parts[i])) {
            return false;
          }
        }
        return decode_type(out.parts[count]);
      }
      case TAG_TUPLE: {
        out.kind = DecodedType::Kind::Tuple;
        u64 count = 0;
        if (!read_length(count) || !plausible_count(count)) {
          return false;
        }
        out.parts.resize(count);
        for (u64 i = 0; i < count; ++i) {
          if (!decode_type(out.parts[i])) {
            return false;
          }
        }
        return true;
      }
      case TAG_NOMINAL: {
        out.kind = DecodedType::Kind::Nominal;
        if (!read_segments(out.path)) {
          return false;
        }
        u64 count = 0;
        if (!read_length(count) || !plausible_count(count)) {
          return false;
        }
        out.args.resize(count);
        for (u64 i = 0; i < count; ++i) {
          if (!decode_type(out.args[i])) {
            return false;
          }
        }
        return true;
      }
      default: return false;
    }
  }

  // Every element costs at least one byte, so a count larger than what
  // is left cannot be honest.
  bool plausible_count(u64 count) const { return count <= text_.size() - at_; }

 private:
  // The deepest type constructor nest the decoder follows.
  // The budget every pass shares (base/nesting.h), so a symbol the
  // compiler can produce always decodes.
  base::NestingGuard nesting_{base::MAX_NESTING};

  std::string_view text_;
  usize at_ = 0;
};

}  // namespace

std::string mangle(const Signature& signature,
                   const ir::Storage& types,
                   const ir::SymbolTable& strings) {
  // The runtime kind has its own encoder; it carries no type
  // information, and letting it fall through here would emit a
  // symbol the decoder rejects.
  DCHECK(signature.kind != Signature::Kind::Runtime);
  if (signature.kind == Signature::Kind::Foreign) {
    return signature.name;
  }
  std::string out;
  out.append(PREFIX);
  out.append(VERSION);
  if (const char kind = kind_tag(signature.kind); kind != '\0') {
    out.push_back(kind);
  }
  append_path(out, signature.path);
  append_length(out, signature.name.size());
  out.append(signature.name);
  Encoder encoder(types, strings, out);
  // A member's identity includes the nominal it is declared on, which a
  // name and a module path cannot express.
  if (signature.kind == Signature::Kind::Assoc ||
      signature.kind == Signature::Kind::Method) {
    encoder.encode_type(signature.owner);
  }
  for (const ir::TypeIdx generic : signature.generics) {
    encoder.encode_type(generic);
  }
  return out;
}

std::string runtime_symbol(std::string_view path) {
  const usize split = path.rfind("::");
  DCHECK(split != 0);
  const std::string_view ns = split == std::string_view::npos
                                  ? std::string_view{}
                                  : path.substr(0, split);
  const std::string_view name =
      split == std::string_view::npos ? path : path.substr(split + 2);
  DCHECK(!name.empty());
  std::string out;
  out.reserve(PREFIX.size() + 2 + path.size() + 8);
  out.append(PREFIX);
  out.append(VERSION);
  out.push_back('r');
  append_runtime_path(out, ns);
  append_length(out, name.size());
  out.append(name);
  return out;
}

std::optional<std::string> runtime_symbol_item(std::string_view text) {
  if (text.size() < PREFIX.size() + 2 || !text.starts_with(PREFIX) ||
      text[PREFIX.size()] != VERSION[0] || text[PREFIX.size() + 1] != 'r') {
    return std::nullopt;
  }
  Decoder decoder(text.substr(PREFIX.size() + 2));
  std::vector<std::string> path;
  std::string name;
  if (!decoder.read_segments(path) || !decoder.read_name(name) ||
      !decoder.at_end()) {
    return std::nullopt;
  }
  std::string out;
  for (const std::string& segment : path) {
    out.append(segment);
    out.append("::");
  }
  out.append(name);
  return out;
}

base::Result<Demangled, DemangleError> demangle(std::string_view text) {
  if (!text.starts_with(PREFIX)) {
    return base::make_err(DemangleError::NotAlcySymbol);
  }
  Decoder decoder(text.substr(PREFIX.size()));
  char version = '\0';
  if (!decoder.read_char(version) || version != VERSION[0]) {
    return base::make_err(DemangleError::UnknownVersion);
  }
  Demangled out;
  char kind = '\0';
  if (!decoder.read_char(kind)) {
    return base::make_err(DemangleError::Malformed);
  }
  switch (kind) {
    case 'f': out.kind = Signature::Kind::Free; break;
    case 'a': out.kind = Signature::Kind::Assoc; break;
    case 'm': out.kind = Signature::Kind::Method; break;
    case 'r': out.kind = Signature::Kind::Runtime; break;
    default: return base::make_err(DemangleError::Malformed);
  }
  if (!decoder.read_segments(out.path) || !decoder.read_name(out.name)) {
    return base::make_err(DemangleError::Malformed);
  }
  // A runtime symbol carries a path and a name and nothing else.
  if (out.kind == Signature::Kind::Runtime) {
    if (!decoder.at_end()) {
      return base::make_err(DemangleError::Malformed);
    }
    return base::make_ok(std::move(out));
  }
  // A member's owner comes before its own type arguments.
  if (out.kind == Signature::Kind::Assoc ||
      out.kind == Signature::Kind::Method) {
    out.has_owner = decoder.decode_type(out.owner);
    if (!out.has_owner) {
      return base::make_err(DemangleError::Malformed);
    }
  }
  while (!decoder.type_list_ended()) {
    out.generics.emplace_back();
    if (!decoder.decode_type(out.generics.back())) {
      return base::make_err(DemangleError::Malformed);
    }
  }
  // Trailing bytes mean the encoding and this decoder disagree.
  if (!decoder.at_end()) {
    return base::make_err(DemangleError::Malformed);
  }
  return base::make_ok(std::move(out));
}

std::string display(const DecodedType& type) {
  switch (type.kind) {
    case DecodedType::Kind::Prim: return type.spelling;
    case DecodedType::Kind::Str: return "str";
    case DecodedType::Kind::Slice: return "[" + display(type.parts.at(0)) + "]";
    case DecodedType::Kind::Ptr: return "ptr";
    case DecodedType::Kind::Ref: return "&" + display(type.parts.at(0));
    case DecodedType::Kind::MutRef: return "&mut " + display(type.parts.at(0));
    case DecodedType::Kind::RawPtr: return "*" + display(type.parts.at(0));
    case DecodedType::Kind::RawMutPtr:
      return "*mut " + display(type.parts.at(0));
    case DecodedType::Kind::Array:
      return "[" + display(type.parts.at(0)) + "; " +
             std::to_string(type.count) + "]";
    // A const argument is spelled as the bare value it carries.
    case DecodedType::Kind::Const: return std::to_string(type.count);
    case DecodedType::Kind::Param: return "T" + std::to_string(type.count);
    case DecodedType::Kind::Tuple: {
      std::string out = "(";
      for (usize i = 0; i < type.parts.size(); ++i) {
        if (i != 0) {
          out.push_back(',');
        }
        out.append(display(type.parts[i]));
      }
      out.push_back(')');
      return out;
    }
    case DecodedType::Kind::Nominal: {
      std::string out;
      for (usize i = 0; i < type.path.size(); ++i) {
        if (i != 0) {
          out.append("::");
        }
        out.append(type.path[i]);
      }
      out.push_back('<');
      for (usize i = 0; i < type.args.size(); ++i) {
        if (i != 0) {
          out.push_back(',');
        }
        out.append(display(type.args[i]));
      }
      out.push_back('>');
      return out;
    }
    case DecodedType::Kind::Unit: return "()";
    case DecodedType::Kind::Never: return "!";
    case DecodedType::Kind::Error: return "error";
    case DecodedType::Kind::Function: return "fn";
    case DecodedType::Kind::Func: {
      if (type.parts.empty()) {
        return type.c_convention ? "extern \"C\" fn" : "fn";
      }
      std::string out = type.c_convention ? "extern \"C\" fn(" : "fn(";
      for (usize i = 0; i + 1 < type.parts.size(); ++i) {
        if (i != 0) {
          out.push_back(',');
        }
        out.append(display(type.parts[i]));
      }
      out.append(") -> ");
      out.append(display(type.parts.back()));
      return out;
    }
  }
  return "?";
}

}  // namespace symbol
