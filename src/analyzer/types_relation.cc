// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <algorithm>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "analyzer/checker.h"
#include "analyzer/diag_code.h"
#include "diag/bag.h"
#include "diag/span.h"
#include "fpag/base/idx.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/str/string_pool_id.h"
#include "i18n/messages.h"
#include "ir/common.h"
#include "ir/storage.h"
#include "ir/storage_builder.h"
#include "ir/type.h"
#include "ir/type_util.h"
#include "source/source.h"

namespace analyzer {

std::string_view Checker::nominal_name(ir::TypeIdx idx) const {
  const auto declaring = nominal_by_type_.find(idx.idx);
  if (declaring != nominal_by_type_.end()) {
    return nominals[declaring->second].name;
  }
  for (const GenericInstance& instance : generic_instances) {
    if (instance.type.idx == idx.idx) {
      return nominals[instance.nominal].name;
    }
  }
  return "type";
}

// Expression checking

bool Checker::is_integer_tag(ir::TypeTag tag) const {
  switch (tag) {
    case ir::TypeTag::I8:
    case ir::TypeTag::I16:
    case ir::TypeTag::I32:
    case ir::TypeTag::I64:
    case ir::TypeTag::U8:
    case ir::TypeTag::U16:
    case ir::TypeTag::U32:
    case ir::TypeTag::U64:
    case ir::TypeTag::Isize:
    case ir::TypeTag::Usize: return true;
    default: return false;
  }
}

bool Checker::is_float_tag(ir::TypeTag tag) const {
  return tag == ir::TypeTag::F32 || tag == ir::TypeTag::F64;
}

// Whether the backend compares the type directly. A nominal type or
// `str` compares through `PartialEq` ; a tuple or array does
// so when each element can be compared directly, because the builtin
// comparison is element-wise.

bool Checker::is_builtin_comparable(ir::TypeIdx type) const {
  const ir::TypeTag tag = tag_of(type);
  if (tag == ir::TypeTag::Void) {
    // The unit value is comparable with itself and always equal: no
    // bytes differ, and the builtin comparison needs no lowering.
    return true;
  }
  if (tag == ir::TypeTag::Char || tag == ir::TypeTag::Rune) {
    return true;
  }
  if (is_integer_tag(tag) || is_float_tag(tag) || tag == ir::TypeTag::I1 ||
      tag == ir::TypeTag::Ptr || ir::is_raw_ptr_type(tag)) {
    return true;
  }
  if (tag == ir::TypeTag::Ref || tag == ir::TypeTag::MutRef) {
    return !holds_fat_reference(type);
  }
  if (tag == ir::TypeTag::Tuple) {
    const ir::TupleType tuple =
        builder.tuple_types()[builder.types()[type].as_tuple()];
    for (const ir::TypeIdx element : tuple.elements) {
      if (!is_builtin_comparable(element)) {
        return false;
      }
    }
    return true;
  }
  if (tag == ir::TypeTag::Array) {
    const ir::ArrayType array =
        builder.array_types()[builder.types()[type].as_array()];
    return is_builtin_comparable(array.element);
  }
  return false;
}

// Whether a type's layout depends on a parameter.
bool Checker::layout_names_param(ir::TypeIdx type) const {
  if (!type.is_valid() || type.idx >= builder.types().size()) {
    return false;
  }
  const ir::TypeNode node = builder.types()[type];
  using T = ir::TypeTag;
  switch (node.tag) {
    case T::Param: return true;
    case T::Ref:
    case T::MutRef:
    case T::RawPtr:
    case T::RawMutPtr:
      return layout_names_param(builder.ref_types()[node.as_ref()].pointee);
    case T::Array:
      return layout_names_param(builder.array_types()[node.as_array()].element);
    case T::Slice:
      return layout_names_param(builder.slice_types()[node.as_slice()].element);
    case T::Tuple: {
      for (const ir::TypeIdx element :
           builder.tuple_types()[node.as_tuple()].elements) {
        if (layout_names_param(element)) {
          return true;
        }
      }
      return false;
    }
    case T::Func: {
      const ir::FuncType shape = builder.func_types()[node.as_func()];
      for (const ir::TypeIdx param : shape.params) {
        if (layout_names_param(param)) {
          return true;
        }
      }
      return layout_names_param(shape.ret);
    }
    case T::Struct:
      for (const ir::TypeIdx arg :
           builder.struct_types()[node.as_struct()].params) {
        if (layout_names_param(arg)) {
          return true;
        }
      }
      return false;
    case T::Enum:
      for (const ir::TypeIdx arg :
           builder.enum_types()[node.as_enum()].params) {
        if (layout_names_param(arg)) {
          return true;
        }
      }
      return false;
    default: return false;
  }
}

bool Checker::holds_fat_reference(ir::TypeIdx type) const {
  const ir::TypeTag tag = tag_of(type);
  if (tag == ir::TypeTag::Ref || tag == ir::TypeTag::MutRef) {
    const ir::TypeIdx pointee =
        builder.ref_types()[builder.types()[type].as_ref()].pointee;
    const ir::TypeTag pointee_tag = tag_of(pointee);
    return pointee_tag == ir::TypeTag::Slice || pointee_tag == ir::TypeTag::Str;
  }
  if (tag == ir::TypeTag::Tuple) {
    const ir::TupleType tuple =
        builder.tuple_types()[builder.types()[type].as_tuple()];
    for (const ir::TypeIdx element : tuple.elements) {
      if (holds_fat_reference(element)) {
        return true;
      }
    }
    return false;
  }
  if (tag == ir::TypeTag::Array) {
    const ir::ArrayType array =
        builder.array_types()[builder.types()[type].as_array()];
    return holds_fat_reference(array.element);
  }
  return false;
}

// User-facing type names: the table spells bool as `i1` and unit as
// `void`, which read poorly in diagnostics.

const char* Checker::pretty_tag(ir::TypeTag tag) {
  switch (tag) {
    case ir::TypeTag::Void: return "()";
    case ir::TypeTag::I1: return "bool";
    case ir::TypeTag::Never: return "!";
    case ir::TypeTag::Str: return "str";
    default: return ir::type_to_str(tag);
  }
}

// Structural type equality. Field slots hold storage copies, so index
// equality under-compares: both sides normalize to their origin first,
// primitives compare by tag, references/tuples/arrays recurse, and
// nominals compare by index. Every cycle passes through a nominal, but a
// seen-pair set guards regardless.

bool Checker::types_equal(ir::TypeIdx a, ir::TypeIdx b) {
  // The normalization is for copies of a type, and equal indexes are the
  // same type whichever node they name.
  if (a.idx == b.idx) {
    return true;
  }
  type_pair_seen_.clear();
  return types_equal_inner(type_origin(a), type_origin(b), type_pair_seen_);
}

bool Checker::types_equal_inner(ir::TypeIdx a,
                                ir::TypeIdx b,
                                std::vector<u64>& seen) {
  // Slot copies nest: tuple and array elements are copies of their own,
  // so each level normalizes before comparing, not just the top one.
  a = type_origin(a);
  b = type_origin(b);
  if (a.idx == b.idx) {
    return true;
  }
  const ir::TypeTag ta = tag_of(a);
  const ir::TypeTag tb = tag_of(b);
  // Neither answer below recurses, so neither has a cycle to guard: the
  // tag decides a mismatch, and a nominal's index is its identity.
  if (ta != tb) {
    return false;
  }
  if (ta == ir::TypeTag::Struct || ta == ir::TypeTag::Enum) {
    return false;
  }
  const u64 key = (static_cast<u64>(a.idx) << 32) | static_cast<u64>(b.idx);
  for (u64 prior : seen) {
    if (prior == key) {
      return true;
    }
  }
  seen.push_back(key);
  switch (ta) {
    case ir::TypeTag::Ref:
    case ir::TypeTag::MutRef:
    case ir::TypeTag::RawPtr:
    case ir::TypeTag::RawMutPtr: {
      const ir::TypeIdx pa =
          builder.ref_types()[builder.types()[a].as_ref()].pointee;
      const ir::TypeIdx pb =
          builder.ref_types()[builder.types()[b].as_ref()].pointee;
      return types_equal_inner(pa, pb, seen);
    }
    case ir::TypeTag::Array: {
      const ir::ArrayType aa =
          builder.array_types()[builder.types()[a].as_array()];
      const ir::ArrayType ab =
          builder.array_types()[builder.types()[b].as_array()];
      return aa.count == ab.count &&
             types_equal_inner(aa.element, ab.element, seen);
    }
    case ir::TypeTag::Slice: {
      const ir::SliceType sa =
          builder.slice_types()[builder.types()[a].as_slice()];
      const ir::SliceType sb =
          builder.slice_types()[builder.types()[b].as_slice()];
      return types_equal_inner(sa.element, sb.element, seen);
    }
    case ir::TypeTag::Tuple: {
      const ir::TupleType ta_t =
          builder.tuple_types()[builder.types()[a].as_tuple()];
      const ir::TupleType tb_t =
          builder.tuple_types()[builder.types()[b].as_tuple()];
      if (ta_t.elements.size() != tb_t.elements.size()) {
        return false;
      }
      for (u32 i = 0; i < ta_t.elements.size(); ++i) {
        if (!types_equal_inner(ta_t.elements[i], tb_t.elements[i], seen)) {
          return false;
        }
      }
      return true;
    }
    case ir::TypeTag::Func: {
      const ir::FuncType fa =
          builder.func_types()[builder.types()[a].as_func()];
      const ir::FuncType fb =
          builder.func_types()[builder.types()[b].as_func()];
      if (fa.params.size() != fb.params.size() ||
          fa.convention != fb.convention) {
        return false;
      }
      for (u32 i = 0; i < fa.params.size(); ++i) {
        if (!types_equal_inner(fa.params[i], fb.params[i], seen)) {
          return false;
        }
      }
      return types_equal_inner(fa.ret, fb.ret, seen);
    }
    case ir::TypeTag::Const: {
      // Equal tags do not make equal arguments: the value is the type.
      const u64 left =
          builder.const_types()[builder.types()[a].as_const()].value;
      const u64 right =
          builder.const_types()[builder.types()[b].as_const()].value;
      return left == right;
    }
    case ir::TypeTag::Param: {
      // The index is the identity: one node serves every item's
      // position with that index, and each item's own scope says what
      // the position means.
      return builder.types()[a].as_param().value ==
             builder.types()[b].as_param().value;
    }
    default: return true;
  }
}

namespace {

constexpr u64 DIGEST_SEED = 0xcbf29ce484222325ULL;
constexpr u64 DIGEST_PRIME = 0x100000001b3ULL;
// Deep enough for any type a declaration writes, and low enough that a
// cycle the seen-pair guard would break cannot run the stack away.
constexpr u32 DIGEST_DEPTH = 32;

u64 digest_mix(u64 digest, u64 value) {
  return (digest ^ value) * DIGEST_PRIME;
}

}  // namespace

u64 Checker::type_shape_digest(ir::TypeIdx type) {
  return type_shape_digest_inner(type, 0);
}

u64 Checker::type_shape_digest_inner(ir::TypeIdx type, u32 depth) {
  type = type_origin(type);
  const ir::TypeTag tag = tag_of(type);
  u64 digest = digest_mix(DIGEST_SEED, static_cast<u64>(tag));
  if (depth >= DIGEST_DEPTH) {
    return digest;
  }
  switch (tag) {
    case ir::TypeTag::Ref:
    case ir::TypeTag::MutRef:
    case ir::TypeTag::RawPtr:
    case ir::TypeTag::RawMutPtr: {
      const ir::TypeIdx pointee =
          builder.ref_types()[builder.types()[type].as_ref()].pointee;
      return digest_mix(digest, type_shape_digest_inner(pointee, depth + 1));
    }
    case ir::TypeTag::Array: {
      const ir::ArrayType array =
          builder.array_types()[builder.types()[type].as_array()];
      digest = digest_mix(digest, array.count);
      return digest_mix(digest,
                        type_shape_digest_inner(array.element, depth + 1));
    }
    case ir::TypeTag::Slice: {
      const ir::SliceType slice =
          builder.slice_types()[builder.types()[type].as_slice()];
      return digest_mix(digest,
                        type_shape_digest_inner(slice.element, depth + 1));
    }
    case ir::TypeTag::Tuple: {
      const ir::TupleType tuple =
          builder.tuple_types()[builder.types()[type].as_tuple()];
      digest = digest_mix(digest, tuple.elements.size());
      for (const ir::TypeIdx element : tuple.elements) {
        digest =
            digest_mix(digest, type_shape_digest_inner(element, depth + 1));
      }
      return digest;
    }
    case ir::TypeTag::Func: {
      const ir::FuncType func =
          builder.func_types()[builder.types()[type].as_func()];
      digest = digest_mix(digest, func.params.size());
      for (const ir::TypeIdx param : func.params) {
        digest = digest_mix(digest, type_shape_digest_inner(param, depth + 1));
      }
      return digest_mix(digest, type_shape_digest_inner(func.ret, depth + 1));
    }
    case ir::TypeTag::Const:
      return digest_mix(
          digest,
          builder.const_types()[builder.types()[type].as_const()].value);
    case ir::TypeTag::Param:
      return digest_mix(digest, builder.types()[type].as_param().value);
    // A nominal compares by index, which is its identity.
    case ir::TypeTag::Struct:
    case ir::TypeTag::Enum:
      return digest_mix(digest, static_cast<u64>(type.idx));
    default: return digest;
  }
}

u64 Checker::args_digest(const std::vector<ir::TypeIdx>& args) {
  u64 digest = digest_mix(DIGEST_SEED, args.size());
  for (const ir::TypeIdx arg : args) {
    digest = digest_mix(digest, type_shape_digest(arg));
  }
  return digest;
}

// `&mut T` coerces to `&T`, and `*mut T` to `*T`: one is the other
// with the unique half dropped, which is a shared reborrow of the
// same referent or the same address without the write permission.

bool Checker::coerces_to_shared(ir::TypeIdx expected, ir::TypeIdx actual) {
  const ir::TypeTag etag = tag_of(expected);
  const ir::TypeTag atag = tag_of(actual);
  const bool ref_pair = etag == ir::TypeTag::Ref && atag == ir::TypeTag::MutRef;
  const bool raw_pair =
      etag == ir::TypeTag::RawPtr && atag == ir::TypeTag::RawMutPtr;
  if (!ref_pair && !raw_pair) {
    return false;
  }
  return builder.ref_types()[builder.types()[expected].as_ref()].pointee.idx ==
         builder.ref_types()[builder.types()[actual].as_ref()].pointee.idx;
}

bool Checker::coerces_array_to_slice(ir::TypeIdx expected, ir::TypeIdx actual) {
  const ir::TypeTag etag = tag_of(expected);
  const ir::TypeTag atag = tag_of(actual);
  if (etag != ir::TypeTag::Ref && etag != ir::TypeTag::MutRef) {
    return false;
  }
  if (atag != ir::TypeTag::Ref && atag != ir::TypeTag::MutRef) {
    return false;
  }
  if (etag == ir::TypeTag::MutRef && atag != ir::TypeTag::MutRef) {
    return false;
  }
  const ir::TypeIdx epointee =
      builder.ref_types()[builder.types()[expected].as_ref()].pointee;
  const ir::TypeIdx apointee =
      builder.ref_types()[builder.types()[actual].as_ref()].pointee;
  if (tag_of(epointee) != ir::TypeTag::Slice) {
    return false;
  }
  if (tag_of(apointee) != ir::TypeTag::Array) {
    return false;
  }
  const ir::SliceType slice =
      builder.slice_types()[builder.types()[epointee].as_slice()];
  const ir::ArrayType array =
      builder.array_types()[builder.types()[apointee].as_array()];
  return types_equal(slice.element, array.element);
}

// Unifies actual against expected, emitting a mismatch diagnostic.
// The coercions it accepts are the two the language has here, a shared
// reborrow and an array-to-slice view; the result is the actual type.
// Error suppresses follow-on diagnostics.

ir::TypeIdx Checker::unify(ir::TypeIdx expected,
                           ir::TypeIdx actual,
                           diag::Span span,
                           std::string_view what,
                           std::optional<diag::Span> expected_origin) {
  const auto relate_expected = [this, span, expected_origin](
                                   diag::DiagnosticBuilder& builder) {
    if (expected_origin.has_value() &&
        expected_origin->file != source::UNKNOWN_FILE &&
        !(*expected_origin == span)) {
      builder.related(*expected_origin,
                      i18n::text<i18n::Key::AnalyzerExpectedTypeDeclaredHere>(
                          bag.language()));
    }
  };
  if (is_error(expected)) {
    return actual;
  }
  if (is_error(actual)) {
    return expected;
  }
  if (types_equal(expected, actual)) {
    return actual;
  }
  if (is_never(expected)) {
    return actual;
  }
  if (is_never(actual)) {
    return expected;
  }
  // A variadic slot's element type is fixed at the call site. Inside
  // the definition-site body it carries a marker, so it unifies with
  // whatever the context expects and is resolved during specialization.
  const ir::TypeIdx slot = variadic_slot_type();
  if (actual.idx == slot.idx) {
    return expected;
  }
  if (expected.idx == slot.idx) {
    return actual;
  }
  // `&mut T` where `&T` is expected is a shared reborrow, not a
  // mismatch. The exclusive reference is consumed at the call, so
  // nothing can write through it while the shared one is live.
  if (coerces_to_shared(expected, actual)) {
    return actual;
  }
  if (coerces_array_to_slice(expected, actual)) {
    return actual;
  }
  // A closure value coerces to the function type its environment fits:
  // the view borrows the environment the value owns.
  if (const ClosureSig* closure = closure_sig_of_type(actual);
      closure != nullptr && tag_of(expected) == ir::TypeTag::Func) {
    const ir::FuncType shape =
        builder.func_types()[builder.types()[expected].as_func()];
    bool matches = shape.params.size() == closure->params.size() &&
                   types_equal(shape.ret, closure->ret);
    for (usize i = 0; matches && i < closure->params.size(); ++i) {
      matches = types_equal(shape.params[i], closure->params[i]);
    }
    if (matches) {
      return expected;
    }
  }
  // An unwritten slot is the one mismatch with an obvious fix, so it
  // gets its own message instead of two type names.
  const ir::TypeIdx uninit_side = uninit_payload(expected).is_valid() ? expected
                                  : uninit_payload(actual).is_valid()
                                      ? actual
                                      : ir::TypeIdx::invalid();
  if (uninit_side.is_valid()) {
    diag::DiagnosticBuilder builder =
        bag.build<i18n::Key::AnalyzerUninitializedValueUsed>(
            DiagCode::TypeMismatch,
            pretty_tag(tag_of(uninit_side == expected ? actual : expected)));
    builder.primary(span);
    relate_expected(builder);
    (void)builder.emit();
    return error_type();
  }
  // A char and a rune are different widths with different promises:
  // ASCII byte versus any Unicode scalar. Name that distinction rather
  // than reporting two short type tags.
  const ir::TypeTag expected_tag = tag_of(expected);
  const ir::TypeTag actual_tag = tag_of(actual);
  if (expected_tag == ir::TypeTag::Char && actual_tag == ir::TypeTag::Rune) {
    diag::DiagnosticBuilder builder =
        bag.build<i18n::Key::AnalyzerExpectedCharFoundRune>(
            DiagCode::TypeMismatch);
    builder.primary(span);
    relate_expected(builder);
    (void)builder.emit();
    return error_type();
  }
  if (expected_tag == ir::TypeTag::Rune && actual_tag == ir::TypeTag::Char) {
    diag::DiagnosticBuilder builder =
        bag.build<i18n::Key::AnalyzerExpectedRuneFoundChar>(
            DiagCode::TypeMismatch);
    builder.primary(span);
    relate_expected(builder);
    (void)builder.emit();
    return error_type();
  }
  diag::DiagnosticBuilder builder =
      bag.build<i18n::Key::AnalyzerTypeMismatchExpectedFound>(
          DiagCode::TypeMismatch, what, type_display(expected),
          type_display(actual));
  builder.primary(span);
  relate_expected(builder);
  (void)builder.emit();
  return error_type();
}

}  // namespace analyzer
