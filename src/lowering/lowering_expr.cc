// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "analyzer/fmt.h"
#include "analyzer/resolve.h"
#include "analyzer/types.h"
#include "ast/ast.h"
#include "base/name.h"
#include "base/nesting.h"
#include "comp/comp_value.h"
#include "debug/dcheck.h"
#include "diag/bag.h"
#include "diag/origin.h"
#include "diag/render.h"
#include "diag/span.h"
#include "fmt/format.h"
#include "fpag/base/idx.h"
#include "fpag/base/numeric.h"
#include "fpag/str/string_interner.h"
#include "fpag/str/string_pool_id.h"
#include "i18n/language.h"
#include "i18n/messages.h"
#include "ir/common.h"
#include "ir/function.h"
#include "ir/immutable.h"
#include "ir/inline_asm.h"
#include "ir/opcode.h"
#include "ir/operand.h"
#include "ir/parametric.h"
#include "ir/seq_builder.h"
#include "ir/storage.h"
#include "ir/storage_builder.h"
#include "ir/type.h"
#include "ir/type_util.h"
#include "lowering/diag_code.h"
#include "lowering/drop_elaboration.h"
#include "lowering/immediate.h"
#include "lowering/lowerer.h"
#include "lowering/lowering.h"
#include "source/source.h"
#include "symbol/mangle.h"
#include "text/unescape.h"

namespace {

using ir::integer_bits;

// The tags whose operator answer is one backend instruction: an integer
// reaches every operator, a float the four rational ones.
bool is_scalar_operator_tag(ir::TypeTag tag) {
  return ir::is_integer_type(tag) || ir::is_float_type(tag);
}

// The longest list of names walked rather than searched: below it a walk
// reads a handful of entries, above it a table of a name order pays for
// itself.
constexpr usize NAME_WALK_LIMIT = 8;

}  // namespace

// The arch half of the inline asm checks. The template must be straight
// line: the block runs with no branch of its own, so a label or a jump
// out of the block would leave the surrounding function's control flow
// undefined. The lists are denylists of the transfers each arch has;
// anything not named here is assumed straight-line and emitted.
bool asm_is_control_flow(std::string_view mnemonic, std::string_view arch) {
  std::string lowered;
  lowered.reserve(mnemonic.size());
  for (char c : mnemonic) {
    lowered.push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c);
  }
  if (arch == "riscv64") {
    std::string_view m = lowered;
    // The compressed prefix `c.beq` is a branch.
    if (m.size() > 2 && m[0] == 'c' && m[1] == '.') {
      m.remove_prefix(2);
    }
    if (m == "j" || m == "jal" || m == "jalr" || m == "jr" || m == "call" ||
        m == "tail") {
      return true;
    }
    // RV64I branches and the `b*z` pseudo ops all start with `b`; no
    // straight-line RV64I/C instruction does.
    return !m.empty() && m[0] == 'b';
  }
  if (arch == "aarch64") {
    // The b-prefixed branches plus the register-testing transfers and
    // the return; no straight-line AArch64 instruction starts with `b`.
    if (lowered == "ret" || lowered == "cbz" || lowered == "cbnz" ||
        lowered == "tbz" || lowered == "tbnz") {
      return true;
    }
    return !lowered.empty() && lowered[0] == 'b';
  }
  const std::string_view m = lowered;
  // jcc/jmp and friends: every j-word on x86-64 is a control transfer.
  if (!m.empty() && m[0] == 'j') {
    return true;
  }
  static constexpr std::string_view CONTROL[] = {
      "call",   "callq",   "lcall",   "lcallq",   "ret",    "retf",   "retfq",
      "lret",   "lretq",   "iret",    "iretq",    "iretd",  "loop",   "loope",
      "loopne", "loopcxz", "sysexit", "sysexitq", "sysret", "sysretq"};
  for (const std::string_view word : CONTROL) {
    if (m == word) {
      return true;
    }
  }
  return false;
}

namespace lowering {

// The evaluator's call path, innermost first: each frame's span
// becomes one evaluation annotation, so the reader walks the chain
// from the failure out to the expression that asked for it. An
// evaluation role keeps it apart from an ordinary related label, and
// the trace is producer order, never re-sorted.
static void attach_eval_trace(diag::DiagnosticBuilder& builder,
                              i18n::Language language,
                              std::span<const diag::Span> trace) {
  for (const diag::Span span : trace) {
    builder.related(diag::text_origin(span),
                    i18n::text<i18n::Key::LowerCompCallPath>(language),
                    diag::AnnotationRole::Evaluation);
  }
}

void Lowerer::unsupported(diag::Span span, std::string_view what) {
  const u32 index = bag.emit<i18n::Key::LowerUnsupportedConstruct>(
      DiagCode::Unsupported, span, what);
  (void)index;
  failed = true;
}

void Lowerer::internal(diag::Span span, std::string_view what) {
  emit_internal_error(bag, span, what);
  failed = true;
}

void Lowerer::summary_drop_not_carried(diag::Span span, ir::TypeIdx type) {
  emit_summary_drop_not_carried(bag, builder.state(), strings, span,
                                canonical_type(type));
  failed = true;
}

void Lowerer::comp_overflow(diag::Span span,
                            std::span<const diag::Span> trace) {
  diag::DiagnosticBuilder builder =
      bag.build<i18n::Key::LowerCompOverflow>(DiagCode::CompOverflow);
  builder.primary(span);
  attach_eval_trace(builder, bag.language(), trace);
  (void)builder.emit();
  failed = true;
}

void Lowerer::comp_div_zero(diag::Span span,
                            std::span<const diag::Span> trace) {
  diag::DiagnosticBuilder builder =
      bag.build<i18n::Key::LowerCompDivisionByZero>(DiagCode::CompDivZero);
  builder.primary(span);
  attach_eval_trace(builder, bag.language(), trace);
  (void)builder.emit();
  failed = true;
}

void Lowerer::comp_oob(diag::Span span, std::span<const diag::Span> trace) {
  diag::DiagnosticBuilder builder =
      bag.build<i18n::Key::LowerCompOutOfBounds>(DiagCode::CompOutOfBounds);
  builder.primary(span);
  attach_eval_trace(builder, bag.language(), trace);
  (void)builder.emit();
  failed = true;
}

void Lowerer::comp_budget(diag::Span span, std::span<const diag::Span> trace) {
  diag::DiagnosticBuilder builder =
      bag.build<i18n::Key::LowerCompBudget>(DiagCode::CompBudget);
  builder.primary(span);
  attach_eval_trace(builder, bag.language(), trace);
  (void)builder.emit();
  failed = true;
}

void Lowerer::comp_expansion_cap(diag::Span span) {
  const u32 index = bag.emit<i18n::Key::LowerCompExpansionCap>(
      DiagCode::CompExpansionCap, span);
  (void)index;
  failed = true;
}

void Lowerer::comp_not_evaluable(diag::Span span,
                                 std::string_view what,
                                 std::span<const diag::Span> trace) {
  diag::DiagnosticBuilder builder = bag.build<i18n::Key::LowerCompNotEvaluable>(
      DiagCode::CompNotEvaluable, what);
  builder.primary(span);
  attach_eval_trace(builder, bag.language(), trace);
  (void)builder.emit();
  failed = true;
}

ir::TypeIdx Lowerer::error_type() {
  return builder.error_type();
}

Val Lowerer::stopped_value() {
  if (failed) {
    return Val{size_one, error_type(), false, false};
  }
  return Val{size_one, builder.never_type(), false, false};
}

bool Lowerer::is_copy_slow(ir::TypeIdx type) {
  constexpr u8 COPY = 1;
  constexpr u8 NOT_COPY = 2;
  const usize index = type.idx;
  const bool copy = ir::is_copy_type(builder.state(), type, pkg.needs_drop,
                                     pkg.not_movable, copy_inside_);
  const usize types = builder.state().types.size();
  if (index < types) {
    if (copy_memo_.size() < types) {
      copy_memo_.resize(types, 0);
    }
    copy_memo_[index] = copy ? COPY : NOT_COPY;
  }
  return copy;
}

bool Lowerer::is_ref_tag(ir::TypeTag tag) const {
  return tag == ir::TypeTag::Ref || tag == ir::TypeTag::MutRef ||
         tag == ir::TypeTag::Ptr;
}

bool Lowerer::can_write_through(ir::TypeTag tag) {
  return tag == ir::TypeTag::MutRef || tag == ir::TypeTag::Ptr;
}

ir::TypeTag Lowerer::literal_tag(ast::LiteralIdx value,
                                 const ir::TypeIdx* expected) {
  const ast::Literal& lit = ast.literals[value];
  if (lit.kind == ast::LiteralKind::Bool) {
    return ir::TypeTag::I1;
  }
  if (lit.kind == ast::LiteralKind::String) {
    return ir::TypeTag::Str;
  }
  if (lit.kind == ast::LiteralKind::Char) {
    if (expected != nullptr && tag_of(*expected) == ir::TypeTag::Rune) {
      return ir::TypeTag::Rune;
    }
    return text::char_literal_value(lit.spelling) <= 0x7F ? ir::TypeTag::Char
                                                          : ir::TypeTag::Rune;
  }
  const bool is_float = lit.kind == ast::LiteralKind::Float;
  if (expected != nullptr) {
    const ir::TypeTag tag = tag_of(*expected);
    const bool matches =
        is_float ? (tag == ir::TypeTag::F32 || tag == ir::TypeTag::F64)
                 : ir::is_integer_type(tag);
    if (matches) {
      return tag;
    }
  }
  struct SuffixTag {
    std::string_view suffix;
    ir::TypeTag tag;
  };
  constexpr SuffixTag SUFFIXES[] = {
      {"f32", ir::TypeTag::F32},     {"f64", ir::TypeTag::F64},
      {"isize", ir::TypeTag::Isize}, {"usize", ir::TypeTag::Usize},
      {"i8", ir::TypeTag::I8},       {"i16", ir::TypeTag::I16},
      {"i32", ir::TypeTag::I32},     {"i64", ir::TypeTag::I64},
      {"u8", ir::TypeTag::U8},       {"u16", ir::TypeTag::U16},
      {"u32", ir::TypeTag::U32},     {"u64", ir::TypeTag::U64},
  };
  for (const SuffixTag& entry : SUFFIXES) {
    if (lit.spelling.size() > entry.suffix.size() &&
        lit.spelling.substr(lit.spelling.size() - entry.suffix.size()) ==
            entry.suffix) {
      return entry.tag;
    }
  }
  return is_float ? ir::TypeTag::F64 : ir::TypeTag::I32;
}

// The value an integer literal spells, negative sign included: the
// source's magnitude wraps the way the release arithmetic does.
u64 integer_literal_value(const ast::Literal& lit, bool negative) {
  if (lit.kind == ast::LiteralKind::Bool) {
    return lit.spelling == "true" ? 1 : 0;
  }
  const u64 value = comp::parse_numeric_value(lit.spelling);
  return negative ? 0 - value : value;
}

// The value a float literal spells, as the widest float.
// The spelling's numeric digits, up to the first character that does
// not belong: the separators and the suffix stay behind.
std::string float_literal_digits(const ast::Literal& lit) {
  std::string digits;
  for (char c : lit.spelling) {
    if (c == '_') {
      continue;
    }
    if ((c >= '0' && c <= '9') || c == '.' || c == 'e' || c == 'E' ||
        c == '+' || c == '-') {
      digits.push_back(c);
    } else {
      break;
    }
  }
  return digits;
}

f64 float_literal_value(const ast::Literal& lit, bool negative) {
  const std::string digits = float_literal_digits(lit);
  const f64 value = digits.empty() ? 0.0 : std::strtod(digits.c_str(), nullptr);
  return negative ? -value : value;
}

Val Lowerer::lower_literal(ast::LiteralIdx lit_idx,
                           const ir::TypeIdx* expected,
                           bool negate) {
  const ast::Literal& lit = ast.literals[lit_idx];
  // A `-` the source wrote in front of the literal; expression negation
  // arrives as its own node, so only a pattern or a folding caller sets
  // this.
  const bool negative = lit.is_negative != negate;
  // An unsuffixed literal whose slot is a type parameter: the checker
  // adopted the parameter, so the value rides as canonical 64 bits - the
  // integer itself, or a float's IEEE pattern - and the specialization
  // re-encodes it for the type the substitution names.
  if (expected != nullptr && tag_of(*expected) == ir::TypeTag::Param &&
      (lit.kind == ast::LiteralKind::Integer ||
       lit.kind == ast::LiteralKind::Float) &&
      !comp::has_type_suffix(lit.spelling)) {
    const u64 bits =
        lit.kind == ast::LiteralKind::Float
            ? std::bit_cast<u64>(float_literal_value(lit, negative))
            : integer_literal_value(lit, negative);
    const ir::Immutable imm =
        lowering::immutable_from_u64(ir::TypeTag::Param, *expected, bits);
    return Val{to_operand(builder.immutable(imm), *expected), *expected, false,
               false};
  }
  const ir::TypeTag tag = literal_tag(lit_idx, expected);
  const ir::TypeIdx type = builder.primitive(tag);
  if (tag == ir::TypeTag::Str) {
    const std::string bytes = text::unescape_string(lit.spelling);
    // A literal with no escape denotes the source's own bytes, and a source
    // lives as long as the table reads it; anything else is copied once.
    const std::string_view inner =
        lit.spelling.size() >= 2
            ? lit.spelling.substr(1, lit.spelling.size() - 2)
            : std::string_view{};
    const str::StringPoolId id =
        bytes == inner ? intern(inner) : intern_copied(bytes);
    if (id == str::INVALID_STRING_POOL_ID) {
      return Val{size_one, error_type(), false, false};
    }
    const ir::ImmutableIdx imm =
        builder.immutable({.type = type, .data = {.str_id_value = id}});
    return Val{to_operand(imm, type), type, false, false};
  }
  if (tag == ir::TypeTag::Char || tag == ir::TypeTag::Rune) {
    const u32 scalar = text::char_literal_value(lit.spelling);
    return Val{imm_from_u64(tag, type, scalar), type, false, false};
  }
  if (tag == ir::TypeTag::F32 || tag == ir::TypeTag::F64) {
    // The digits round once, to the literal's own type: a
    // value read through `f64` and cast rounds twice, and the second
    // rounding can land on the neighbour of the one the digits name.
    ir::Immutable imm{.type = type, .data = {}};
    if (tag == ir::TypeTag::F32) {
      f32 value = comp::parse_f32_value(lit.spelling);
      if (negative) {
        value = -value;
      }
      imm.data.f32_value = value;
    } else {
      f64 value = comp::parse_f64_value(lit.spelling);
      if (negative) {
        value = -value;
      }
      imm.data.f64_value = value;
    }
    const ir::ImmutableIdx idx = builder.immutable(imm);
    return Val{to_operand(idx, type), type, false, false};
  }
  return Val{imm_from_u64(tag, type, integer_literal_value(lit, negative)),
             type, false, false};
}

ir::OperandIdx Lowerer::imm_from_u64(ir::TypeTag tag,
                                     ir::TypeIdx type,
                                     u64 value) {
  return lowering::imm_from_u64(builder, tag, type, value);
}

// Address of a place expression. Non-places diagnose: checking
// accepts any inner shape for borrows, lowering needs an origin.
Val Lowerer::place_addr(ast::ExprIdx expr) {
  const ast::ExprNode& node = ast.exprs[expr];
  switch (node.kind) {
    case ast::ExprKind::Path: {
      const ast::ExprPath& path = node.payload.get<ast::ExprPath>();
      const std::span<const ast::Ident> segments = ast.paths[path.idx].segments;
      if (segments.size() == 1) {
        if (const Local* local = lookup_local(segments[0].name)) {
          return Val{to_operand(local->addr, local->type), local->type, true,
                     true};
        }
        // A `const` item names no storage of its own, so lending it a
        // reference materializes the value into a temporary and lends
        // that.
        if (const auto* info = lookup_static(module, segments[0].name)) {
          if (info->is_const && info->init.is_valid()) {
            Val value = lower_path(expr, nullptr);
            if (failed || terminated_cur()) {
              return value;
            }
            return address_of(value);
          }
        }
      }
      unsupported(node.span, "borrowed place");
      return Val{size_one, error_type(), true, false};
    }
    case ast::ExprKind::Field: {
      Val base = place_addr(node.payload.get<ast::ExprField>().receiver);
      if (failed) {
        return base;
      }
      return field_addr(base, node.payload.get<ast::ExprField>().name.name,
                        node.span);
    }
    case ast::ExprKind::Index: {
      const ast::ExprIndex& index = node.payload.get<ast::ExprIndex>();
      // A variadic slot is a runtime parameter, not a place inside an
      // aggregate; lending it by reference borrows that parameter.
      const ir::TypeIdx selected = expr_type(expr);
      if (!variadic_slots_.empty() && tag_of(selected) == ir::TypeTag::Tuple) {
        const ir::TupleType& shape =
            builder.tuple_types()[builder.types()[selected].as_tuple()];
        if (shape.elements.size() == 1 &&
            tag_of(shape.elements[0]) == ir::TypeTag::Error) {
          CompVal position;
          if (!comp_lowering_.evaluate(module, index.index, position)) {
            return Val{size_one, error_type(), true, false};
          }
          if (position.value.tag != CompValue::Tag::Int ||
              position.value.int_value >= variadic_slots_.size()) {
            internal(node.span, "variadic slot out of range");
            return Val{size_one, error_type(), true, false};
          }
          return variadic_slots_[static_cast<usize>(position.value.int_value)];
        }
      }
      if (const analyzer::CheckedModule::CallTarget* target = call_target(expr);
          target != nullptr) {
        return lower_spec_index(expr, target, true);
      }
      Val base = place_addr(index.receiver);
      if (failed) {
        return base;
      }
      Val position = lower_expr(index.index, nullptr);
      if (failed) {
        return Val{size_one, error_type(), true, false};
      }
      return checked_index_addr(base, position, node.span);
    }
    case ast::ExprKind::Deref: {
      // A reference local is a place that holds the address; the place
      // `*p` names is the one that address points at. A raw pointer is
      // the address itself and names the same kind of place.
      const ast::ExprIdx inner_expr = node.payload.get<ast::ExprDeref>().inner;
      Val inner = materialize(lower_expr(inner_expr, nullptr));
      if (failed) {
        return Val{size_one, error_type(), true, false};
      }
      const ir::TypeTag tag = tag_of(inner.type);
      if (tag != ir::TypeTag::Ref && tag != ir::TypeTag::MutRef &&
          !ir::is_raw_ptr_type(tag)) {
        internal(node.span, "dereference of a non-reference");
        return Val{size_one, error_type(), true, false};
      }
      const ir::TypeIdx pointee =
          builder.ref_types()[builder.types()[inner.type.idx].as_ref()].pointee;
      // A shared or exclusive reference names a place its taker still
      // owns, unlike a raw pointer, which carries no owner. A reference
      // an unsafe call produced is that call's to name: the contract it
      // asks the caller to keep, not the borrow rule, governs reading
      // what it points at.
      bool borrowed = tag == ir::TypeTag::Ref || tag == ir::TypeTag::MutRef;
      if (borrowed && unsafe_call_result(inner_expr)) {
        borrowed = false;
      }
      return Val{inner.op, pointee, true, true, borrowed};
    }
    default:
      // A temporary takes a slot in this frame, so a borrow of it names
      // storage: `a.eq(&2)` borrows a materialized operand, and an
      // owning value becomes an unnamed local the drop walk ends at the
      // enclosing block, so the borrow is read and retired once and no
      // reference outlives it.
      {
        Val value = lower_expr(expr, nullptr);
        if (failed || terminated_cur()) {
          return Val{size_one, error_type(), true, false};
        }
        const ir::TypeIdx type = value.type;
        if (tag_of(type) == ir::TypeTag::Error) {
          unsupported(node.span, "borrowed temporary");
          return Val{size_one, error_type(), true, false};
        }
        Val place = address_of(value);
        if (failed) {
          return Val{size_one, error_type(), true, false};
        }
        if (may_end(type)) {
          const ir::Operand& operand = builder.state().operands[place.op.idx];
          if (operand.is<ir::RegisterIdx>()) {
            locals.emplace_back(std::string_view(), operand.as_register(),
                                type);
            record_event(OwnershipEvent::Kind::Bind,
                         static_cast<u32>(locals.size() - 1), {}, node.span);
            // A reference taken of the temporary names its slot, so a
            // value the slot is stored into has to outlive it.
            borrow_sources.push_back(static_cast<u32>(locals.size() - 1));
          }
        }
        return Val{place.op, type, true, true, false};
      }
  }
}

// Whether `expr` is a call to an intrinsic the compiler owns whose
// signature is `unsafe`: only those hand out a reference to storage
// the caller owns, which is what lets the allocator's accessors be
// read as a move. An ordinary `unsafe fn` returns a borrow like any
// other, and the `unsafe` opt-in keeps the move rule for it.
bool Lowerer::unsafe_call_result(ast::ExprIdx expr) const {
  // An `unsafe { ... }` block is a spelling of the same call, so the
  // rule sees through it.
  while (ast.exprs[expr].kind == ast::ExprKind::Block) {
    const ast::ExprNode& block_node = ast.exprs[expr];
    if (!block_node.payload.get<ast::ExprBlock>().is_unsafe) {
      return false;
    }
    const ast::Block& block =
        ast.blocks[block_node.payload.get<ast::ExprBlock>().block];
    if (!block.value.is_valid()) {
      return false;
    }
    expr = block.value;
  }
  const ast::ExprNode& node = ast.exprs[expr];
  if (node.kind != ast::ExprKind::Call) {
    return false;
  }
  const ast::ExprIdx callee = node.payload.get<ast::ExprCall>().callee;
  const analyzer::CheckedModule::CallTarget* target = call_target(callee);
  if (target == nullptr || target->is_method) {
    return false;
  }
  const analyzer::CheckedModule::FnSig& sig =
      pkg.modules[target->module].functions[target->index];
  return sig.is_unsafe && ast.items[sig.item].kind == ast::ItemKind::Intrinsic;
}

// Whether `expr` names storage rather than a temporary: a local or a
// projection through one. Reference receivers that name storage are
// borrowed in place, so a method on a field updates the field instead
// of a copy.
bool Lowerer::is_rooted_place(ast::ExprIdx expr) const {
  const ast::ExprNode& node = ast.exprs[expr];
  switch (node.kind) {
    case ast::ExprKind::Path: {
      const ast::ExprPath& path = node.payload.get<ast::ExprPath>();
      const std::span<const ast::Ident> segments = ast.paths[path.idx].segments;
      return segments.size() == 1 && lookup_local(segments[0].name) != nullptr;
    }
    case ast::ExprKind::Field:
      return is_rooted_place(node.payload.get<ast::ExprField>().receiver);
    case ast::ExprKind::Index:
      return is_rooted_place(node.payload.get<ast::ExprIndex>().receiver);
    case ast::ExprKind::Deref:
      // The pointer may come from any expression; the storage it names
      // outlives the call.
      return true;
    default: return false;
  }
}

// Bounds-checked address of base[position]: panics out of bounds.
// The base must be a direct array address; indexing through a
// reference cannot project through codegen's alloca tracking.
Val Lowerer::checked_index_addr(Val base, Val position, diag::Span span) {
  if (base.address && is_slice_ref(base.type)) {
    // Indexing a slice: materialize the fat struct, project its
    // fields, check the runtime length, and offset the buffer. The
    // borrow checker anchors the projection to the loans the value
    // carries and extends the element, so the place stays tied to
    // whatever the view was taken from.
    const Val material = materialize(base);
    ir::OperandIdx bytes = ir::OperandIdx::invalid();
    ir::OperandIdx len = ir::OperandIdx::invalid();
    if (!slice_parts(material, bytes, len)) {
      return Val{size_one, error_type(), true, false};
    }
    const ir::TypeIdx usize_ty = usize_type();
    Val wide = position;
    if (tag_of(position.type) != tag_of(usize_ty)) {
      const ir::RegisterIdx casted =
          emit(ir::Opcode::TypeCast, usize_ty, {use_value(position)});
      if (failed) {
        return Val{size_one, error_type(), true, false};
      }
      wide = Val{to_operand(casted, usize_ty), usize_ty, false, false};
    }
    const ir::TypeIdx boolean = builder.primitive(ir::TypeTag::I1);
    const ir::RegisterIdx in_bounds =
        emit(ir::Opcode::Lt, boolean, {use_value(wide), len});
    const ir::BlockIdx ok_block = reserve_block();
    const ir::BlockIdx bad_block = reserve_block();
    emit_cond_br(to_operand(in_bounds, boolean), ok_block, bad_block);
    switch_to(bad_block);
    emit_panic(span, str_operand("index out of bounds"));
    switch_to(ok_block);
    if (failed) {
      return Val{size_one, error_type(), true, false};
    }
    const ir::SliceType& shape =
        builder.state().slice_types
            [builder.state().types[slice_pointee(base.type)].as_slice()];
    // ElemOffset names an element loan: its destination carries the
    // element reference, so the borrow checker extends the buffer's
    // place with an element step instead of covering the whole
    // buffer. Exclusive exactly when the slice itself is.
    const bool exclusive = tag_of(base.type) == ir::TypeTag::MutRef;
    const ir::TypeIdx elem_ref =
        builder.reference_type(shape.element, exclusive);
    const ir::RegisterIdx elem =
        emit(ir::Opcode::ElemOffset, elem_ref, {bytes, use_value(wide)},
             {.inbounds = true});
    if (failed) {
      return Val{size_one, error_type(), true, false};
    }
    // The elements belong to whatever owns the buffer the view reads.
    return Val{to_operand(elem, shape.element), shape.element, true, base.place,
               true};
  }
  if (!base.address || tag_of(base.type) != ir::TypeTag::Array) {
    unsupported(span, "index through reference");
    return Val{size_one, error_type(), true, false};
  }
  const ir::ArrayType& shape =
      builder.state().array_types[builder.state().types[base.type].as_array()];
  // A literal index the array's own length admits needs no check: the
  // address is in bounds by arithmetic, not by test.
  const ir::Operand& position_operand = builder.state().operands[position.op];
  if (position_operand.is<ir::ImmutableIdx>()) {
    const u64 value = builder.state()
                          .immutables[position_operand.as_immutable()]
                          .as_u64_integer(tag_of(position.type));
    if (value < shape.count) {
      const ir::RegisterIdx gep =
          emit(ir::Opcode::GetElementPtr, shape.element,
               {base.op, zero_i32, position.op}, {.inbounds = true});
      return Val{to_operand(gep, shape.element), shape.element, true,
                 base.place, base.borrowed};
    }
  }
  const ir::TypeIdx usize_ty = usize_type();
  Val wide = position;
  if (tag_of(position.type) != tag_of(usize_ty)) {
    const ir::RegisterIdx casted =
        emit(ir::Opcode::TypeCast, usize_ty, {use_value(position)});
    if (failed) {
      return Val{size_one, error_type(), true, false};
    }
    wide = Val{to_operand(casted, usize_ty), usize_ty, false, false};
  }
  const ir::TypeIdx count_ty = usize_ty;
  ir::Immutable imm{.type = count_ty, .data = {}};
  if (ir::pointer_width_tag(tag_of(count_ty), width) == ir::TypeTag::U64) {
    imm.data.u64_value = shape.count;
  } else {
    imm.data.u32_value = static_cast<u32>(shape.count);
  }
  const ir::OperandIdx count = to_operand(builder.immutable(imm), count_ty);
  const ir::TypeIdx boolean = builder.primitive(ir::TypeTag::I1);
  const ir::RegisterIdx in_bounds =
      emit(ir::Opcode::Lt, boolean, {use_value(wide), count});
  const ir::BlockIdx ok_block = reserve_block();
  const ir::BlockIdx bad_block = reserve_block();
  emit_cond_br(to_operand(in_bounds, boolean), ok_block, bad_block);
  switch_to(bad_block);
  emit_panic(span, str_operand("index out of bounds"));
  switch_to(ok_block);
  if (failed) {
    return Val{size_one, error_type(), true, false};
  }
  const ir::RegisterIdx gep =
      emit(ir::Opcode::GetElementPtr, shape.element,
           {base.op, zero_i32, use_value(wide)}, {.inbounds = true});
  return Val{to_operand(gep, shape.element), shape.element, true, base.place,
             base.borrowed};
}

ir::OperandIdx Lowerer::index_operand(u32 index) {
  const ir::TypeIdx i32_ty = builder.primitive(ir::TypeTag::I32);
  ir::Immutable imm{.type = i32_ty, .data = {}};
  imm.data.i32_value = static_cast<i32>(index);
  return to_operand(builder.immutable(imm), i32_ty);
}

const std::vector<u32>& Lowerer::name_order(
    u32 key,
    std::span<const std::string_view> names) {
  const auto cached = name_orders_.find(key);
  if (cached != name_orders_.end()) {
    return cached->second;
  }
  std::vector<u32> order(names.size());
  for (u32 i = 0; i < static_cast<u32>(names.size()); ++i) {
    order[i] = i;
  }
  std::sort(order.begin(), order.end(),
            [names](u32 a, u32 b) { return names[a] < names[b]; });
  return name_orders_.emplace(key, std::move(order)).first->second;
}

bool Lowerer::name_index_of(u32 key,
                            std::span<const std::string_view> names,
                            std::string_view name,
                            u32& index_out) {
  const std::vector<u32>& order = name_order(key, names);
  const auto found = std::lower_bound(
      order.begin(), order.end(), name,
      [names](u32 at, std::string_view wanted) { return names[at] < wanted; });
  if (found == order.end() || names[*found] != name) {
    return false;
  }
  index_out = *found;
  return true;
}

bool Lowerer::struct_field_index(ir::TypeIdx type,
                                 std::string_view name,
                                 u32& index_out) {
  const ir::TypeIdx origin = canonical_type(type);
  // Where a structure's shape is recorded, by the type it was recorded for.
  // A field access asked by walking every structure in the package, so one
  // access cost the package.
  const auto declaring = structs_.find(origin.idx);
  if (declaring == structs_.end()) {
    return false;
  }
  const auto& fields = declaring->second->fields;
  if (fields.size() > NAME_WALK_LIMIT) {
    return name_index_of(origin.idx, fields, name, index_out);
  }
  for (u32 i = 0; i < static_cast<u32>(fields.size()); ++i) {
    if (base::same_name(fields[i], name)) {
      index_out = i;
      return true;
    }
  }
  return false;
}

ir::TypeIdx Lowerer::field_type_of(ir::TypeIdx base,
                                   u32 index,
                                   diag::Span span) {
  const ir::TypeTag tag = tag_of(base);
  if (tag == ir::TypeTag::Struct) {
    const ir::StructType& struct_type =
        builder.state().struct_types[builder.state().types[base].as_struct()];
    if (index < struct_type.fields.size()) {
      return struct_type.fields[index];
    }
  } else if (tag == ir::TypeTag::Tuple) {
    const ir::TupleType& tuple_type =
        builder.state().tuple_types[builder.state().types[base].as_tuple()];
    if (index < tuple_type.elements.size()) {
      return tuple_type.elements[index];
    }
  } else if (tag == ir::TypeTag::Ref || tag == ir::TypeTag::MutRef) {
    const ir::TypeIdx pointee =
        builder.state().ref_types[builder.state().types[base].as_ref()].pointee;
    return field_type_of(pointee, index, span);
  }
  internal(span, "field type without declaration");
  return error_type();
}

void Lowerer::bind_pattern(ast::PatternIdx pattern, Val init) {
  if (nesting_.exhausted()) {
    report_nesting(ast.patterns[pattern].span);
    failed = true;
    return;
  }
  const base::NestingScope scope(nesting_);
  const ast::PatternNode& node = ast.patterns[pattern];
  switch (node.kind) {
    case ast::PatternKind::Range: failed = true; return;
    case ast::PatternKind::Name:
    case ast::PatternKind::Wildcard:
      // A wildcard binding of a droppable place discards it by ending
      // it, so a destructured field nothing binds still runs its
      // destructor. A wildcard parameter keeps the value for the
      // function's own scope exit.
      if (!binding_param_ && init.address && may_end(init.type)) {
        // A guard runs after the pattern's discards would, so a discard
        // under a guard waits for the arm's commit: a false guard falls
        // through with the value whole for the next arm to take.
        if (guard_arm_) {
          guarded_discards_.push_back(init);
        } else {
          record_drop_in_place(init.op, init.type, node.span);
        }
      }
      break;
    case ast::PatternKind::Ident:
    case ast::PatternKind::MutIdent: {
      std::string_view name;
      if (node.kind == ast::PatternKind::Ident) {
        name = node.payload.ident.name.name;
      } else {
        name = node.payload.mut_ident.name.name;
      }
      if (tag_of(init.type) == ir::TypeTag::Void) {
        locals.emplace_back(name, ir::RegisterIdx(base::INVALID_IDX),
                            init.type);
        return;
      }
      // A guard sees the binding, but a by-value binding of a non-`Copy`
      // value would already have taken it when the guard runs, and a
      // false guard falls through to the next arm with the value gone.
      // The move is refused; a `match` on a reference binds by reference
      // and carries no such hazard.
      if (guard_arm_ && !is_copy(init.type)) {
        const u32 index = bag.emit<i18n::Key::LowerGuardMovesBinding>(
            DiagCode::GuardMovesBinding, node.span, name);
        (void)index;
        failed = true;
        return;
      }
      // A by-value binding reads the place out, so the move event lands
      // here, where the place is known: the place's owner ends nothing
      // of what the binding now owns.
      record_move_event(init, node.span);
      const Val material = materialize(init);
      const ir::RegisterIdx addr =
          emit(ir::Opcode::Alloca, init.type, {size_one});
      emit_void(ir::Opcode::Store, {material.op, to_operand(addr, init.type)});
      locals.emplace_back(name, addr, init.type);
      record_event(OwnershipEvent::Kind::Bind,
                   static_cast<u32>(locals.size() - 1), {}, node.span);
      addr_names_.push_back({addr, name, binding_param_});
      record_debug_var(addr, name, init.type, node.span, binding_param_);
      return;
    }
    case ast::PatternKind::Tuple: {
      if (node.payload.tuple.path.is_valid()) {
        unsupported(node.span, "variant pattern in lowering");
        return;
      }
      if (init.place && destructure_refused(init.type, init.op, node.span)) {
        return;
      }
      Val base = address_of(init);
      if (failed) {
        return;
      }
      for (u32 i = 0; i < static_cast<u32>(node.payload.tuple.elements.size());
           ++i) {
        const ir::TypeIdx element_type = field_type_of(base.type, i, node.span);
        const ir::RegisterIdx gep =
            emit(ir::Opcode::GetElementPtr, element_type,
                 {base.op, zero_i32, index_operand(i)}, {.inbounds = true});
        Val element{to_operand(gep, element_type), element_type, true,
                    init.place};
        bind_pattern(node.payload.tuple.elements[i], element);
        if (failed) {
          return;
        }
      }
      return;
    }
    case ast::PatternKind::Struct: {
      if (init.place && destructure_refused(init.type, init.op, node.span)) {
        return;
      }
      Val base = address_of(init);
      if (failed) {
        return;
      }
      for (const ast::FieldPattern& field : node.payload.strukt.fields) {
        u32 index = 0;
        if (!struct_field_index(base.type, field.name.name, index)) {
          internal(field.name.span, "pattern field without declaration");
          return;
        }
        const ir::TypeIdx element_type =
            field_type_of(base.type, index, node.span);
        const ir::RegisterIdx gep =
            emit(ir::Opcode::GetElementPtr, element_type,
                 {base.op, zero_i32, index_operand(index)}, {.inbounds = true});
        bind_pattern(field.pattern, Val{to_operand(gep, element_type),
                                        element_type, true, init.place});
        if (failed) {
          return;
        }
      }
      return;
    }
    case ast::PatternKind::Ref: {
      // Through a reference pattern the inner name observes the
      // pointer slot itself.
      const Val material = materialize(init);
      const ir::RegisterIdx addr =
          emit(ir::Opcode::Alloca, init.type, {size_one});
      emit_void(ir::Opcode::Store, {material.op, to_operand(addr, init.type)});
      bind_pattern(node.payload.ref.inner,
                   Val{to_operand(addr, init.type), init.type, true, false});
      return;
    }
    case ast::PatternKind::Literal:
      unsupported(node.span, "refutable pattern in lowering");
      return;
    case ast::PatternKind::Or:
      // Nested alternatives need the distributive expansion
      // `(A | B, x) => (A, x) | (B, x)`, which desugaring does not do.
      // Rejecting here is honest; the top-level form is handled by
      // condition_alternatives and expand_or_arms.
      unsupported(node.span, "or-pattern nested inside another pattern");
      return;
  }
}

Val Lowerer::lower_path(ast::ExprIdx expr, const ir::TypeIdx* expected) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::PathIdx path = node.payload.get<ast::ExprPath>().idx;
  const std::span<const ast::Ident> segments = ast.paths[path].segments;
  if (const auto* constant = pkg.modules[module].associated_const_of(path)) {
    CompVal value;
    if (!comp_lowering_.evaluate_item(constant->module, constant->init,
                                      value)) {
      return Val{size_one, error_type(), false, false};
    }
    return comp_lowering_.materialize(value, node.span);
  }
  if (segments.size() == 1) {
    const std::string_view name = segments[0].name;
    // A value-parameter use is a compile-time constant: emit the value
    // its use was checked under, with the annotation's integer type.
    if (const auto* splice = value_splice(expr)) {
      return Val{
          imm_from_u64(tag_of(splice->type), splice->type, splice->value),
          splice->type, false, false};
    }
    if (const Local* local = lookup_local(name)) {
      if (tag_of(local->type) == ir::TypeTag::Void) {
        return Val{size_one, local->type, false, false};
      }
      // A read of a reference is a read of whatever it names, so the
      // binding it reaches keeps the referent, not the alias.
      if (carries_borrow(local->type)) {
        record_alias(*local);
      }
      return Val{to_operand(local->addr, local->type), local->type, true, true};
    }
    // Comp bindings never take runtime addresses; splice the value.
    for (usize i = comp_scope_.size(); i-- > 0;) {
      if (base::same_name(comp_scope_[i].first, name)) {
        return comp_lowering_.materialize(comp_scope_[i].second, node.span);
      }
    }
    if (const auto* info = lookup_static(module, name)) {
      return lower_static_ref(*info, expected, node.span);
    }
  }
  // A static or const a module prefix reaches: the declaration lives in
  // another module, and the checker recorded the use because this side
  // walks no module paths.
  if (const auto* info = pkg.modules[module].static_of(path)) {
    return lower_static_ref(*info, expected, node.span);
  }
  // A named function coerced to a closure value packs its code
  // with a null environment, like any closure literal.
  if (closure_fn(expr) != nullptr) {
    return lower_closure(expr);
  }
  if (const auto* use = variant_use(path)) {
    // Unit values stand alone; payload constructors need call syntax
    // (checking enforced this).
    const std::vector<ir::TypeIdx> payloads =
        variant_payload(use->enum_type, use->variant);
    if (!payloads.empty()) {
      internal(node.span, "variant without call");
      return Val{size_one, error_type(), false, false};
    }
    const ir::TypeIdx enum_ty = use->enum_type;
    const ir::RegisterIdx addr = emit(ir::Opcode::Alloca, enum_ty, {size_one});
    // The representation - a discriminant, or the payload's spare
    // pattern - belongs to the backend: the place is the
    // enum and this names the variant it holds.
    emit_void(ir::Opcode::EnumTagSet,
              {to_operand(addr, enum_ty), disc_operand(use->variant)});
    return Val{to_operand(addr, enum_ty), enum_ty, true, false};
  }
  internal(node.span, "path without lowering");
  return Val{size_one, error_type(), false, false};
}

ir::ExternalFunctionIdx Lowerer::declare_external(
    std::string_view name,
    ir::TypeIdx ret,
    const std::vector<ir::TypeIdx>& params) {
  for (const ExtEntry& entry : exts) {
    if (base::same_name(entry.name, name)) {
      return entry.idx;
    }
  }
  ir::TypeSeq seq;
  for (ir::TypeIdx param : params) {
    seq.push(storage_copy(param));
  }
  // A C entry point keeps its own name: it is not ours to encode. The
  // name may be a caller's temporary (a runtime symbol is built per
  // call), so the table copies it.
  const str::StringPoolId interned = intern_copied(name);
  if (interned == str::INVALID_STRING_POOL_ID) {
    return ir::ExternalFunctionIdx(base::INVALID_IDX);
  }
  const ir::ExternalFunctionIdx idx =
      builder.external_function({.meta = {.return_type = ret,
                                          .param_types = seq.finish(),
                                          .name = interned,
                                          .path = str::EMPTY_STRING_ID,
                                          .kind = ir::SymbolKind::Foreign,
                                          .generics = ir::TypeIdxRange{}},
                                 .calling_conv = ir::CallingConvention::C});
  exts.push_back({std::string(name), idx});
  return idx;
}

const analyzer::CheckedModule::VariantUse* Lowerer::variant_use(
    ast::PathIdx path) const {
  return variant_use_in(path, cur_inst_);
}

const analyzer::CheckedModule::VariantUse* Lowerer::variant_use_in(
    ast::PathIdx path,
    u32 inst) const {
  const auto found = variants_.find((static_cast<u64>(path.idx) << 32) |
                                    static_cast<u64>(inst));
  if (found != variants_.end()) {
    return found->second;
  }
  return nullptr;
}

const analyzer::CheckedModule::ValueSplice* Lowerer::value_splice(
    ast::ExprIdx expr) const {
  return value_splice_in(expr, cur_inst_);
}

const analyzer::CheckedModule::ValueSplice* Lowerer::value_splice_in(
    ast::ExprIdx expr,
    u32 inst) const {
  return pkg.modules[module].value_splice_of(expr, inst);
}

const analyzer::CheckedModule::EnumInfo* Lowerer::enum_info(
    ir::TypeIdx type) const {
  const auto found = enums_.find(type.idx);
  if (found != enums_.end()) {
    return found->second;
  }
  return nullptr;
}

// Variant index by trailing name against a known enum type, for
// patterns (checking validated the match).
bool Lowerer::variant_index(ir::TypeIdx enum_type,
                            std::string_view name,
                            u32& index_out) {
  const auto* info = enum_info(enum_type);
  if (info == nullptr) {
    return false;
  }
  const std::span<const std::string_view> names = info->variants;
  if (names.size() > NAME_WALK_LIMIT) {
    return name_index_of(type_origin(enum_type).idx, names, name, index_out);
  }
  for (u32 i = 0; i < static_cast<u32>(names.size()); ++i) {
    if (base::same_name(names[i], name)) {
      index_out = i;
      return true;
    }
  }
  return false;
}

std::vector<ir::TypeIdx> Lowerer::variant_payload(ir::TypeIdx enum_type,
                                                  u32 variant) {
  const ir::EnumType& enum_ty =
      builder.state().enum_types[builder.state().types[enum_type].as_enum()];
  std::vector<ir::TypeIdx> payloads;
  u32 at = enum_ty.variants.head().idx + variant;
  const ir::EnumVariantType& variant_ty =
      builder.state().enum_variant_types[ir::EnumVariantTypeIdx(at)];
  for (ir::TypeIdx field : variant_ty.fields) {
    payloads.push_back(field);
  }
  return payloads;
}

ir::TypeIdxRange Lowerer::variant_fields(ir::TypeIdx enum_type, u32 variant) {
  const ir::EnumType& enum_ty =
      builder.state().enum_types[builder.state().types[enum_type].as_enum()];
  const u32 at = enum_ty.variants.head().idx + variant;
  return builder.state().enum_variant_types[ir::EnumVariantTypeIdx(at)].fields;
}

Val Lowerer::lower_variant_construct(
    ast::ExprIdx expr,
    const analyzer::CheckedModule::VariantUse* use) {
  const ast::ExprNode& call = ast.exprs[expr];
  const std::vector<ir::TypeIdx> payloads =
      variant_payload(use->enum_type, use->variant);
  if (call.payload.get<ast::ExprCall>().args.size() != payloads.size()) {
    internal(call.span, "variant arity");
    return Val{size_one, error_type(), false, false};
  }
  const ir::TypeIdx enum_ty = use->enum_type;
  const ir::RegisterIdx addr = emit(ir::Opcode::Alloca, enum_ty, {size_one});
  emit_void(ir::Opcode::EnumTagSet,
            {to_operand(addr, enum_ty), disc_operand(use->variant)});
  if (is_unit_payload(payloads)) {
    // Lower for effects; nothing is stored.
    for (usize i = 0; i < payloads.size(); ++i) {
      Val value =
          lower_moved(call.payload.get<ast::ExprCall>().args[i], &payloads[i]);
      if (failed || terminated_cur()) {
        return stopped_value();
      }
      mark_move(value);
    }
  } else if (!payloads.empty()) {
    // The payload lives in the place, so a value built here outlives
    // this frame and can be returned. The field address is the
    // backend's: the place is the enum and the index names the field.
    const Val place{to_operand(addr, enum_ty), enum_ty, true, false};
    for (usize i = 0; i < payloads.size(); ++i) {
      Val value =
          lower_moved(call.payload.get<ast::ExprCall>().args[i], &payloads[i]);
      if (failed || terminated_cur()) {
        return stopped_value();
      }
      const ir::RegisterIdx field =
          enum_field_addr(place, enum_ty, use->variant, static_cast<u32>(i));
      emit_void(ir::Opcode::Store,
                {use_value(value), to_operand(field, payloads[i])});
    }
  }
  return Val{to_operand(addr, enum_ty), enum_ty, true, false};
}

// The address of a payload field: the place names the enum and the
// variant and field say what is wanted, while the representation - a
// niche's spare pattern or the area after a tag - is the backend's
ir::RegisterIdx Lowerer::enum_field_addr(Val place,
                                         ir::TypeIdx enum_type,
                                         u32 variant,
                                         u32 field) {
  const std::vector<ir::TypeIdx> payloads = variant_payload(enum_type, variant);
  DCHECK(field < payloads.size());
  return emit(ir::Opcode::EnumFieldAddr, payloads[field],
              {place.op, disc_operand(variant), index_operand(field)});
}

ir::RegisterIdx Lowerer::enum_field_ref_addr(Val place,
                                             ir::TypeIdx enum_type,
                                             u32 variant,
                                             u32 field) {
  const std::vector<ir::TypeIdx> payloads = variant_payload(enum_type, variant);
  DCHECK(field < payloads.size());
  const ir::TypeIdx ptr = builder.reference_type(payloads[field], false);
  const ir::RegisterIdx at = enum_field_addr(place, enum_type, variant, field);
  // The address arrives labelled with the field's own type; the
  // reference spells the same place as what a binding reads through.
  return emit(ir::Opcode::TypeCast, ptr, {to_operand(at, ptr)});
}

ir::OperandIdx Lowerer::disc_operand(u32 discriminant) {
  const ir::TypeIdx i32_ty = builder.primitive(ir::TypeTag::I32);
  ir::Immutable imm{.type = i32_ty, .data = {}};
  imm.data.i32_value = static_cast<i32>(discriminant);
  return to_operand(builder.immutable(imm), i32_ty);
}

Val Lowerer::lower_closure(ast::ExprIdx expr) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ir::TypeIdx type = expr_type(expr);
  // A literal's own type is the nominal whose one field is its
  // environment; a context that wants a bare function type gets the
  // view, which borrows the value. A coerced named function has no
  // environment at all.
  // A coerced generic or `extern "C" fn` is the bare code pointer, not
  // an environment-carrying closure: no wrapper, no environment slot.
  if (const analyzer::CheckedModule::ClosureFn* fn_value = closure_fn(expr);
      fn_value != nullptr) {
    const analyzer::CheckedModule::FnSig sig =
        pkg.modules[fn_value->module].functions[fn_value->index];
    const bool generic = fn_value->generic;
    const bool extern_c =
        sig.item.is_valid() && ast.items[sig.item].kind == ast::ItemKind::Fn &&
        ast.items[sig.item].payload.get<ast::ItemFn>().is_extern_c;
    if (generic || extern_c) {
      ir::OperandIdx callee_op = ir::OperandIdx::invalid();
      if (generic) {
        const std::vector<ir::TypeIdx>& args =
            fn_instance_args(fn_value->module, fn_value->index);
        const ir::ParametricCalleeIdx callee =
            generic_callee(sig.item, args, node.span);
        callee_op =
            builder.operand(ir::Operand::from_parametric_callee(callee, type));
      } else {
        const ir::FunctionIdx fn =
            fn_index(fn_value->module, sig.item, sig.name, sig.params, sig.ret,
                     fn_value->inst, {}, ir::SymbolKind::Free);
        if (!fn.is_valid()) {
          return Val{size_one, error_type(), false, false};
        }
        callee_op = builder.operand(ir::Operand::from_function(fn, type));
      }
      const ir::RegisterIdx dst =
          emit(ir::Opcode::FunctionPointer, type, {callee_op});
      return Val{to_operand(dst, type), type, false, false};
    }
  }
  const bool as_view = tag_of(type) == ir::TypeTag::Func;
  // A closure literal has a checked record with its captures; a
  // coerced named function has none, because it captures nothing.
  const analyzer::CheckedModule::ClosureLit* lit = closure_lit(expr);
  if (lit == nullptr && closure_fn(expr) == nullptr) {
    internal(node.span, "closure without checking");
    return Val{size_one, error_type(), false, false};
  }
  // Both forms share one signature: the literal's recorded function
  // type, or the function type a named function coerces from.
  const ir::TypeIdx sig_type = lit == nullptr ? type : lit->func_type;
  if (!sig_type.is_valid() || tag_of(sig_type) != ir::TypeTag::Func) {
    internal(node.span, "closure without type");
    return Val{size_one, error_type(), false, false};
  }
  // Copied out before emitting anything: interning below may move
  // the tables the shape borrows.
  std::vector<ir::TypeIdx> params;
  const ir::FuncType& shape =
      builder.state().func_types[builder.state().types[sig_type].as_func()];
  params.reserve(shape.params.size());
  for (ir::TypeIdx param : shape.params) {
    params.push_back(param);
  }
  const ir::TypeIdx ret = shape.ret;
  // The environment the synthetic function receives is a reference
  // to the tuple the creation site builds; a closure without
  // captures receives none.
  using Capture = analyzer::CheckedModule::ClosureLit::Capture;
  const std::vector<Capture> no_captures;
  const std::vector<Capture>& captures =
      lit == nullptr ? no_captures : lit->captures;
  const ir::TypeIdx env_ty = closure_env_type(captures);
  // The closure body is lowered on its own, so the outer place each
  // reference capture borrows is recorded here, where it is still in
  // scope: the body's keep check needs that place's extent, not the
  // capture list's order.
  const u64 closure_key = (static_cast<u64>(expr.idx) << 32) | cur_inst_;
  closure_body_depth_[closure_key] = frame_depth_ + 1;
  if (!captures.empty()) {
    std::vector<u32> outer;
    outer.reserve(captures.size());
    for (const Capture& capture : captures) {
      const Local* local = lookup_local(capture.name);
      u32 place = ~0u;
      if (local != nullptr && capture.mode != ast::CaptureMode::Move) {
        // A capture that borrows another closure's capture names the
        // same place; a local of this frame packs this frame's depth and
        // the local's index, so a deeper frame sorts after it.
        place = local->outer_index != ~0u
                    ? local->outer_index
                    : ((frame_depth_ << 24) |
                       static_cast<u32>(local - locals.data()));
      }
      outer.push_back(place);
    }
    closure_capture_outer_[closure_key] = std::move(outer);
  }
  const ir::TypeIdx env_ref_ty = captures.empty()
                                     ? ir::TypeIdx::invalid()
                                     : builder.reference_type(env_ty, false);
  const ir::FunctionIdx fn =
      closure_fn_index(module, expr, params, ret, cur_inst_, env_ref_ty);
  if (!fn.is_valid()) {
    return Val{size_one, error_type(), false, false};
  }
  // The environment both forms lay out: one field per capture, a
  // reference or a copied value.
  const ir::TypeIdx ptr_ty = builder.primitive(ir::TypeTag::Ptr);
  const ir::TypeIdx code_ty = builder.primitive(ir::TypeTag::Function);
  // Ends one capture into the environment tuple that starts at
  // `env_at`: a move hands the value over, a borrow names the captured
  // local.
  auto store_captures = [&](ir::OperandIdx env_at) -> bool {
    for (usize i = 0; i < captures.size() && !failed; ++i) {
      const Capture& capture = captures[i];
      const Local* local = lookup_local(capture.name);
      if (local == nullptr) {
        internal(node.span, "capture without local");
        return false;
      }
      const ir::TypeIdx field_ty =
          capture.mode == ast::CaptureMode::Move
              ? capture.type
              : builder.reference_type(capture.type,
                                       capture.mode == ast::CaptureMode::Mut);
      const ir::RegisterIdx field = emit(ir::Opcode::GetElementPtr, field_ty,
                                         {env_at, zero_i32, index_operand(i)});
      ir::OperandIdx value(base::INVALID_IDX);
      if (capture.mode == ast::CaptureMode::Move) {
        // A Copy value: what the closure holds is its own.
        Val place{to_operand(local->addr, capture.type), capture.type, true,
                  true};
        value = use_value(place);
      } else {
        const ir::RegisterIdx loan =
            emit(ir::Opcode::Borrow, field_ty,
                 {to_operand(local->addr, capture.type)});
        value = to_operand(loan, field_ty);
      }
      emit_void(ir::Opcode::Store, {value, to_operand(field, field_ty)});
    }
    return !failed;
  };
  if (!as_view) {
    // The value owns its environment: one field, holding the tuple the
    // captures lay out, and ending the value ends them.
    const ir::TypeIdx self_type =
        lit == nullptr ? ir::TypeIdx::invalid() : lit->self_type;
    if (!self_type.is_valid()) {
      internal(node.span, "closure without a nominal type");
      return Val{size_one, error_type(), false, false};
    }
    const ir::RegisterIdx addr =
        emit(ir::Opcode::Alloca, self_type, {size_one});
    const ir::RegisterIdx env =
        emit(ir::Opcode::GetElementPtr, env_ty,
             {to_operand(addr, self_type), zero_i32, index_operand(0)});
    if (failed) {
      return Val{size_one, error_type(), false, false};
    }
    if (!captures.empty() && !store_captures(to_operand(env, env_ty))) {
      return Val{size_one, error_type(), false, false};
    }
    return Val{to_operand(addr, self_type), self_type, true, false};
  }
  // The view packs code with its environment, the way the function
  // type lays out. A closure with no captures keeps a null slot.
  const ir::RegisterIdx addr = emit(ir::Opcode::Alloca, type, {size_one});
  const ir::RegisterIdx code =
      emit(ir::Opcode::GetElementPtr, code_ty,
           {to_operand(addr, type), zero_i32, index_operand(0)});
  emit_void(ir::Opcode::Store,
            {builder.operand(ir::Operand::from_function(fn, code_ty)),
             to_operand(code, code_ty)});
  if (failed) {
    return Val{size_one, error_type(), false, false};
  }
  const ir::RegisterIdx env =
      emit(ir::Opcode::GetElementPtr, ptr_ty,
           {to_operand(addr, type), zero_i32, index_operand(1)});
  if (!captures.empty()) {
    // The environment: the borrows and copies here are what the view
    // carries, and borrowing the slot itself is what keeps the closure
    // from outliving the frame. An environment that owns anything
    // becomes a named local, so the drop pass ends it with the scope
    // the closure was written in.
    const ir::RegisterIdx slot = emit(ir::Opcode::Alloca, env_ty, {size_one});
    if (failed) {
      return Val{size_one, error_type(), false, false};
    }
    if (may_end(env_ty)) {
      locals.emplace_back("$closure", slot, env_ty);
      // The captures are in the slot by now, so the place owns what
      // it holds; without the event the walk reads the slot as never
      // owned and the scope's end leaves the captures behind.
      record_event(OwnershipEvent::Kind::Bind,
                   static_cast<u32>(locals.size() - 1), {}, node.span);
    }
    if (!store_captures(to_operand(slot, env_ty))) {
      return Val{size_one, error_type(), false, false};
    }
    const ir::RegisterIdx slot_ref =
        emit(ir::Opcode::Borrow, builder.reference_type(env_ty, false),
             {to_operand(slot, env_ty)});
    emit_void(ir::Opcode::Store,
              {to_operand(slot_ref, ptr_ty), to_operand(env, ptr_ty)});
    if (failed) {
      return Val{size_one, error_type(), false, false};
    }
    return Val{to_operand(addr, type), type, true, false};
  }
  const ir::RegisterIdx null =
      emit(ir::Opcode::TypeCast, ptr_ty, {const_usize(0)});
  emit_void(ir::Opcode::Store,
            {to_operand(null, ptr_ty), to_operand(env, ptr_ty)});
  if (failed) {
    return Val{size_one, error_type(), false, false};
  }
  return Val{to_operand(addr, type), type, true, false};
}

Val Lowerer::lower_indirect_call(ast::ExprIdx expr) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprCall& call = node.payload.get<ast::ExprCall>();
  Val callee = lower_expr(call.callee, nullptr);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  // A closure value's implementation is the function the lowering
  // registered for its literal. A view would carry the
  // value's own address as its environment; the direct call hands that
  // address over as the first argument instead, so a call on a closure
  // nominal has no view and no indirect call.
  const ClosureEntry* closure = tag_of(callee.type) == ir::TypeTag::Func
                                    ? nullptr
                                    : closure_entry(callee.type);
  const bool direct = closure_has_code(closure);
  if (!direct && tag_of(callee.type) != ir::TypeTag::Func) {
    // A closure value calls through the view its nominal makes.
    callee = closure_view(callee);
    if (failed || tag_of(callee.type) == ir::TypeTag::Error) {
      return Val{size_one, error_type(), false, false};
    }
  }
  const ir::TypeIdx shape_type = direct ? closure->func : callee.type;
  std::vector<ir::TypeIdx> params;
  const ir::FuncType& shape =
      builder.state().func_types[builder.state().types[shape_type].as_func()];
  params.reserve(shape.params.size());
  for (ir::TypeIdx param : shape.params) {
    params.push_back(param);
  }
  const ir::TypeIdx ret = shape.ret;
  if (call.args.size() != params.size()) {
    internal(node.span, "call arity");
    return Val{size_one, error_type(), false, false};
  }
  std::vector<ir::OperandIdx> ops;
  if (direct) {
    // The environment the registered function takes first: the value's
    // own address, the pointer a view would carry. An environment
    // reference goes through the argument path so the borrow checker
    // records the loan a call takes on the closure - and refuses a
    // closure a move already gave away; a captureless closure keeps
    // the opaque pointer, which reads nothing.
    const Val place = callee.address ? callee : address_of(callee);
    if (failed || terminated_cur()) {
      return stopped_value();
    }
    const ir::TypeIdx env_param = fns[closure->fn.idx].params[0];
    const ir::TypeTag env_tag = tag_of(env_param);
    ops.push_back(builder.operand(ir::Operand::from_function(
        closure->fn, builder.primitive(ir::TypeTag::Function))));
    if (env_tag == ir::TypeTag::Ref || env_tag == ir::TypeTag::MutRef) {
      ops.push_back(arg_for(place, env_param));
    } else {
      // A captureless closure's environment is the opaque pointer,
      // which reads nothing: the value's address goes as it is.
      ops.push_back(place.op);
    }
  } else {
    ops.push_back(use_value(callee));
  }
  for (usize i = 0; i < call.args.size(); ++i) {
    Val arg = lower_moved(call.args[i], &params[i]);
    if (failed || terminated_cur()) {
      return stopped_value();
    }
    ops.push_back(arg_for(arg, params[i]));
  }
  if (tag_of(ret) == ir::TypeTag::Never) {
    emit_void(ir::Opcode::Call, ops);
    emit_void(ir::Opcode::Unreachable, {});
    return Val{size_one, ret, false, false};
  }
  if (tag_of(ret) == ir::TypeTag::Void) {
    emit_void(ir::Opcode::Call, ops);
    return Val{size_one, ret, false, false};
  }
  const ir::RegisterIdx dst = emit(ir::Opcode::Call, ret, ops);
  return Val{to_operand(dst, ret), ret, false, false};
}

Val Lowerer::lower_kept_argument(ast::ExprIdx expr,
                                 ir::TypeIdx param,
                                 ast::ItemIdx callee,
                                 usize index,
                                 std::vector<ast::ExprIdx>& borrowed_places,
                                 std::vector<KeptValue>& kept) {
  if (can_write_through(tag_of(param))) {
    // An explicit borrow lends the place it points at, so a mutable
    // reference argument lends its pointee the way a method receiver
    // does.
    ast::ExprIdx place = expr;
    if (ast.exprs[place].kind == ast::ExprKind::Borrow) {
      place = ast.exprs[place].payload.get<ast::ExprBorrow>().inner;
    }
    if (is_rooted_place(place)) {
      borrowed_places.push_back(place);
    }
  }
  const usize sources_from = borrow_sources.size();
  Val arg = lower_moved(expr, &param);
  if (failed || terminated_cur()) {
    return arg;
  }
  kept.push_back(KeptValue{expr, arg.type, sources_from, callee,
                           static_cast<u32>(index),
                           declares_borrow(callee, index, param)});
  return arg;
}

bool Lowerer::lower_call_arguments(std::span<const ast::ExprIdx> args,
                                   std::span<const ir::TypeIdx> params,
                                   std::span<const u32> skip,
                                   std::optional<ast::ExprIdx> receiver_place,
                                   std::vector<ir::OperandIdx>& ops,
                                   ast::ItemIdx callee,
                                   usize first_param) {
  std::vector<ast::ExprIdx> borrowed_places;
  if (receiver_place.has_value()) {
    borrowed_places.push_back(*receiver_place);
  }
  std::vector<KeptValue> kept;
  usize skip_at = 0;
  for (usize i = 0; i < args.size(); ++i) {
    if (skip_at < skip.size() && skip[skip_at] == i) {
      ++skip_at;
      continue;
    }
    Val arg = lower_kept_argument(args[i], params[i], callee, first_param + i,
                                  borrowed_places, kept);
    if (failed || terminated_cur()) {
      return false;
    }
    ops.push_back(arg_for(arg, params[i]));
  }
  record_keep_edges(kept, borrowed_places);
  if (check_kept_values(kept, borrowed_places)) {
    failed = true;
    return false;
  }
  return true;
}

Val Lowerer::lower_call(ast::ExprIdx expr) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprCall& call = node.payload.get<ast::ExprCall>();
  // Intrinsics by name (checking rejected shadowing definitions).
  if (ast.exprs[call.callee].kind == ast::ExprKind::Path) {
    const ast::ExprPath& path =
        ast.exprs[call.callee].payload.get<ast::ExprPath>();
    const ast::PathIdx path_idx = path.idx;
    if (ast.paths[path_idx].segments.size() == 1) {
      const std::string_view name = ast.paths[path_idx].segments[0].name;
      if (name == "panic" && lookup_local(name) == nullptr &&
          lookup_static(module, name) == nullptr) {
        bool shadowed = false;
        for (const auto& checked : pkg.modules) {
          for (const auto& fn : checked.functions) {
            if (fn.name == name) {
              shadowed = true;
              break;
            }
          }
          if (shadowed) {
            break;
          }
        }
        if (!shadowed) {
          return lower_panic(expr);
        }
      }
    }
  }
  const analyzer::CheckedModule::CallTarget* target = call_target(call.callee);
  if (target == nullptr) {
    // A call through a function value carries the value as its
    // callee; the signature comes from the value's type.
    if (indirect_call(call.callee) != nullptr) {
      return lower_indirect_call(expr);
    }
    // Checking records free, associated, and method callees; the
    // remainder is variant construction.
    if (ast.exprs[call.callee].kind == ast::ExprKind::Path) {
      const ast::ExprPath& path =
          ast.exprs[call.callee].payload.get<ast::ExprPath>();
      const ast::PathIdx path_idx = path.idx;
      if (const auto* use = variant_use(path_idx)) {
        return lower_variant_construct(expr, use);
      }
    }
    internal(node.span, "call without target");
    return Val{size_one, error_type(), false, false};
  }
  if (target->is_method) {
    return lower_associated_call(expr);
  }
  const analyzer::CheckedModule& def = pkg.modules[target->module];
  const analyzer::CheckedModule::FnSig& sig = def.functions[target->index];
  if (ast.items[sig.item].kind == ast::ItemKind::Intrinsic) {
    return lower_intrinsic_call(
        expr, sig, fn_instance_args(target->module, target->index));
  }
  const std::optional<u32> summary = summary_module_of(sig.item);
  if (summary.has_value()) {
    return lower_summary_call(expr, sig.name, sig.params, sig.ret, sig.item,
                              *summary, call.args, std::nullopt,
                              fn_instance_args(target->module, target->index));
  }
  if (sig.is_extern) {
    return lower_extern_call(expr, sig);
  }
  const bool expanded_fmt =
      analyzer::is_expanded_name(sig.name, analyzer::FMT_EXPANDED_NAMES) &&
      pkg.tree.is_staged_item("fmt", sig.item);
  const bool expanded_io =
      analyzer::is_expanded_name(sig.name, analyzer::IO_EXPANDED_NAMES) &&
      pkg.tree.is_staged_item("io", sig.item);
  if (expanded_fmt || expanded_io) {
    // Every expanded wrapper is a parametric expansion body: the
    // collected arguments become Param slots that each call site
    // specializes. The format string rides the comp-argument key, so a
    // body is generated once per spelling and arity.
    const std::vector<u32> comp = comp_positions(sig.item);
    std::vector<ir::TypeIdx> collected;
    for (usize i = sig.params.size(); i < call.args.size(); ++i) {
      collected.push_back(expr_type(call.args[i]));
    }
    CompVal fmt_val;
    if (!comp_lowering_.evaluate(module, call.args[0], fmt_val) ||
        fmt_val.value.tag != CompValue::Tag::Str) {
      if (!failed) {
        internal(node.span, "format string without value");
      }
      return stopped_value();
    }
    std::vector<ir::TypeIdx> body_params = sig.params;
    std::vector<ir::TypeIdx> type_args;
    for (usize i = 0; i < collected.size(); ++i) {
      const ir::TypeIdx slot = builder.param_type(static_cast<u32>(i));
      body_params.push_back(slot);
      type_args.push_back(slot);
    }
    const ir::FunctionIdx body_fn = fn_index(
        pkg.modules[target->module].module, sig.item, sig.name, body_params,
        sig.ret, analyzer::NO_INST, {std::move(fmt_val)}, ir::SymbolKind::Free,
        type_args, ir::TypeIdx::invalid(), /*parametric=*/true);
    if (!body_fn.is_valid()) {
      return stopped_value();
    }
    builder.add_parametric_function(body_fn);
    std::vector<ir::OperandIdx> ops;
    if (!lower_call_arguments(call.args, body_params, comp, std::nullopt, ops,
                              sig.item, 0)) {
      return stopped_value();
    }
    const ir::ParametricCalleeIdx callee = parametric_callee_record(
        ir::ParametricCalleeKind::Generic, body_fn, str::INVALID_STRING_POOL_ID,
        str::INVALID_STRING_POOL_ID, collected);
    if (failed) {
      return stopped_value();
    }
    std::vector<ir::TypeIdx> call_params;
    usize comp_at_check = 0;
    for (usize i = 0; i < body_params.size(); ++i) {
      if (comp_at_check < comp.size() && comp[comp_at_check] == i) {
        ++comp_at_check;
        continue;
      }
      call_params.push_back(body_params[i]);
    }
    return emit_parametric_call(ops, call_params, sig.ret, callee, node.span);
  }
  if (sig.inst == analyzer::PARAM_INST ||
      signature_mentions_param(sig.params, sig.ret, ir::TypeIdx::invalid()) ||
      parametric_fn_by_item_.contains(sig.item.idx)) {
    // The callee is a generic item: the call records the arguments the
    // definition-site check resolved, and the specialization
    // instantiates it.
    if (call.args.size() != sig.params.size()) {
      internal(node.span, "call arity");
      return Val{size_one, error_type(), false, false};
    }
    // The places this call lends to the callee: a value it keeps can
    // land in any of them, so it has to outlive them.
    std::vector<ir::OperandIdx> args;
    if (!lower_call_arguments(call.args, sig.params, {}, std::nullopt, args,
                              sig.item, 0)) {
      return stopped_value();
    }
    const ir::ParametricCalleeIdx callee = generic_callee(
        sig.item, fn_instance_args(target->module, target->index), node.span);
    if (failed) {
      return stopped_value();
    }
    return emit_parametric_call(args, sig.params, sig.ret, callee, node.span);
  }
  const std::vector<u32> comp = comp_positions(sig.item);
  std::vector<CompVal> comp_args;
  for (u32 pos : comp) {
    CompVal arg;
    if (!comp_lowering_.evaluate(module, call.args[pos], arg)) {
      return Val{size_one, error_type(), false, false};
    }
    comp_args.push_back(std::move(arg));
  }
  // Trailing arguments of a specialized variadic call become runtime
  // parameters of the generated body. Their types are part of the key,
  // so each call site gets a body with its own slot types.
  std::vector<ir::TypeIdx> specialized_params = sig.params;
  if (call.args.size() > sig.params.size()) {
    for (usize i = sig.params.size(); i < call.args.size(); ++i) {
      specialized_params.push_back(expr_type(call.args[i]));
    }
  }
  const ir::FunctionIdx fn =
      fn_index(target->module, sig.item, sig.name, specialized_params, sig.ret,
               callee_inst(target), std::move(comp_args));
  if (!fn.is_valid()) {
    return Val{size_one, error_type(), false, false};
  }
  if (call.args.size() < sig.params.size()) {
    internal(node.span, "call arity");
    return Val{size_one, error_type(), false, false};
  }
  std::vector<ir::OperandIdx> ops;
  ops.push_back(builder.operand(ir::Operand::from_function(
      fn, builder.primitive(ir::TypeTag::Function))));
  // The places this call lends to the callee: a value it keeps can land
  // in any of them, so it has to outlive them.
  if (!lower_call_arguments(call.args, specialized_params, comp, std::nullopt,
                            ops, sig.item, 0)) {
    return stopped_value();
  }
  if (tag_of(sig.ret) == ir::TypeTag::Never) {
    emit_void(ir::Opcode::Call, ops);
    emit_void(ir::Opcode::Unreachable, {});
    return Val{size_one, sig.ret, false, false};
  }
  if (tag_of(sig.ret) == ir::TypeTag::Void) {
    emit_void(ir::Opcode::Call, ops);
    return Val{size_one, sig.ret, false, false};
  }
  const ir::RegisterIdx dst = emit(ir::Opcode::Call, sig.ret, ops);
  return Val{to_operand(dst, sig.ret), sig.ret, false, false};
}

Val Lowerer::lower_associated_call(ast::ExprIdx expr) {
  const ast::ExprNode& call = ast.exprs[expr];
  const analyzer::CheckedModule::CallTarget* target =
      call_target(call.payload.get<ast::ExprCall>().callee);
  if (target == nullptr || !target->is_method) {
    internal(call.span, "call without target");
    return Val{size_one, error_type(), false, false};
  }
  const analyzer::CheckedModule& def = pkg.modules[target->module];
  const analyzer::CheckedModule::MethodInfo& info = def.methods[target->index];
  if (info.receiver != analyzer::CheckedModule::ReceiverKind::None) {
    internal(call.span, "method without receiver");
    return Val{size_one, error_type(), false, false};
  }
  const std::span<const ast::ExprIdx> args =
      call.payload.get<ast::ExprCall>().args;
  const std::optional<u32> summary = summary_module_of(info.item);
  if (summary.has_value()) {
    std::vector<ir::TypeIdx> type_args = receiver_type_args(info.self_type);
    for (const ir::TypeIdx arg : info.method_args) {
      type_args.push_back(arg);
    }
    return lower_summary_call(expr, info.name, info.params, info.ret, info.item,
                              *summary, args, std::nullopt, type_args);
  }
  if (!info.item.is_valid()) {
    // An associated function a bound names: the parametric form knows
    // the spec and the name, and the specialization resolves the
    // implementation.
    if (args.size() != info.params.size()) {
      internal(call.span, "call arity");
      return Val{size_one, error_type(), false, false};
    }
    std::vector<ir::OperandIdx> ops;
    for (usize i = 0; i < args.size(); ++i) {
      Val arg = lower_moved(args[i], &info.params[i]);
      if (failed || terminated_cur()) {
        return stopped_value();
      }
      ops.push_back(arg_for(arg, info.params[i]));
    }
    const str::StringPoolId spec_name =
        info.spec < pkg.specs.size() ? intern_name(pkg.specs[info.spec].name)
                                     : str::INVALID_STRING_POOL_ID;
    const ir::ParametricCalleeIdx callee = parametric_callee_record(
        ir::ParametricCalleeKind::Dispatch, ir::FunctionIdx::invalid(),
        spec_name, intern_name(info.name), {info.self_type});
    if (failed) {
      return stopped_value();
    }
    return emit_parametric_call(ops, info.params, info.ret, callee, call.span);
  }
  if (info.method_inst == analyzer::PARAM_INST ||
      signature_mentions_param(info.params, info.ret, info.self_type) ||
      (info.item.is_valid() &&
       parametric_fn_by_item_.contains(info.item.idx))) {
    // The associated function is a generic item: the call records it
    // with the arguments the receiver's instantiation resolved.
    if (args.size() != info.params.size()) {
      internal(call.span, "call arity");
      return Val{size_one, error_type(), false, false};
    }
    std::vector<ir::OperandIdx> ops;
    if (!lower_call_arguments(args, info.params, {}, std::nullopt, ops,
                              info.item, 0)) {
      return stopped_value();
    }
    std::vector<ir::TypeIdx> type_args = receiver_type_args(info.self_type);
    for (const ir::TypeIdx arg : info.method_args) {
      type_args.push_back(arg);
    }
    const ir::ParametricCalleeIdx callee =
        generic_callee(info.item, type_args, call.span);
    if (failed) {
      return stopped_value();
    }
    return emit_parametric_call(ops, info.params, info.ret, callee, call.span);
  }
  const std::vector<u32> comp = comp_positions(info.item);
  std::vector<CompVal> comp_args;
  for (u32 pos : comp) {
    CompVal arg;
    if (!comp_lowering_.evaluate(module, args[pos], arg)) {
      return Val{size_one, error_type(), false, false};
    }
    comp_args.push_back(std::move(arg));
  }
  const ir::FunctionIdx fn =
      fn_index(target->module, info.item, info.name, info.params, info.ret,
               callee_inst(target), std::move(comp_args), ir::SymbolKind::Assoc,
               /*extra_generics=*/{}, info.self_type);
  if (!fn.is_valid()) {
    internal(call.span, "call without function");
    return Val{size_one, error_type(), false, false};
  }
  // Recorded params already exclude the receiver: associated
  // functions lower like free functions.
  if (args.size() != info.params.size()) {
    internal(call.span, "call arity");
    return Val{size_one, error_type(), false, false};
  }
  std::vector<ir::OperandIdx> ops;
  ops.push_back(builder.operand(ir::Operand::from_function(
      fn, builder.primitive(ir::TypeTag::Function))));
  if (!lower_call_arguments(args, info.params, comp, std::nullopt, ops,
                            info.item, 0)) {
    return stopped_value();
  }
  if (tag_of(info.ret) == ir::TypeTag::Void) {
    emit_void(ir::Opcode::Call, ops);
    return Val{size_one, info.ret, false, false};
  }
  const ir::RegisterIdx dst = emit(ir::Opcode::Call, info.ret, ops);
  return Val{to_operand(dst, info.ret), info.ret, false, false};
}

// Calls through an intrinsic declaration: known names map to
// runtime hooks or IR operations. The one undeclared legacy name,
// `panic`, still arrives through lower_panic.
ir::RegisterIdx Lowerer::emit_heap_alloc(ir::TypeIdx elem,
                                         ir::TypeIdx ref_ty,
                                         ir::OperandIdx count,
                                         diag::Span span) {
  const ir::TypeIdx ptr_ty = builder.primitive(ir::TypeTag::Ptr);
  const ir::TypeIdx usize_ty = usize_type();
  // The runtime counts bytes; the compiler supplies the element size
  // and alignment it reserved them at.
  const ir::RegisterIdx bytes = emit_type_query(ir::Opcode::TypeSizeOf, elem);
  const ir::RegisterIdx align = emit_type_query(ir::Opcode::TypeAlignOf, elem);
  if (failed) {
    return ir::RegisterIdx(base::INVALID_IDX);
  }
  const ir::RegisterIdx total =
      emit(ir::Opcode::IntMul, usize_ty, {to_operand(bytes, usize_ty), count});
  if (failed) {
    return ir::RegisterIdx(base::INVALID_IDX);
  }
  // A byte count that wrapped would reserve a smaller block than the
  // caller believes it owns; a zero-sized element cannot overflow.
  {
    const ir::TypeIdx boolean = builder.primitive(ir::TypeTag::I1);
    const ir::RegisterIdx no_bytes = emit(
        ir::Opcode::Eq, boolean, {to_operand(bytes, usize_ty), const_usize(0)});
    const ir::BlockIdx check_block = reserve_block();
    const ir::BlockIdx checked_block = reserve_block();
    emit_cond_br(to_operand(no_bytes, boolean), checked_block, check_block);
    switch_to(check_block);
    const ir::RegisterIdx limit =
        emit(ir::Opcode::UintDiv, usize_ty,
             {const_usize(~0ull), to_operand(bytes, usize_ty)});
    const ir::RegisterIdx too_big =
        emit(ir::Opcode::Gt, boolean, {count, to_operand(limit, usize_ty)});
    const ir::BlockIdx panic_block = reserve_block();
    emit_cond_br(to_operand(too_big, boolean), panic_block, checked_block);
    switch_to(panic_block);
    emit_panic(span, str_operand("capacity overflow"));
    switch_to(checked_block);
    if (failed) {
      return ir::RegisterIdx(base::INVALID_IDX);
    }
  }
  const ir::ExternalFunctionIdx ext = declare_external(
      symbol::runtime_symbol("alloc"), ptr_ty, {usize_ty, usize_ty});
  const ir::RegisterIdx result =
      emit(ir::Opcode::Call, ptr_ty,
           {builder.operand(ir::Operand::from_external_function(
                ext, builder.primitive(ir::TypeTag::Function))),
            to_operand(total, usize_ty), to_operand(align, usize_ty)});
  if (failed) {
    return ir::RegisterIdx(base::INVALID_IDX);
  }
  // The caller's `&mut` return is a reference; the runtime pointer
  // needs its pointee label for later element offsets.
  return emit(ir::Opcode::TypeCast, ref_ty, {to_operand(result, ptr_ty)});
}

// A call into a package a summary answers for: the callee's code lives
// in the dependency's own artifact, so the call names a symbol the
// linker resolves, and only the surface's own types - primitives and
// references over them - pass this way.

Val Lowerer::lower_summary_call(ast::ExprIdx expr,
                                std::string_view name,
                                std::span<const ir::TypeIdx> params,
                                ir::TypeIdx ret,
                                ast::ItemIdx item,
                                u32 module,
                                std::span<const ast::ExprIdx> args,
                                std::optional<Val> receiver,
                                const std::vector<ir::TypeIdx>& type_args) {
  const ast::ExprNode& node = ast.exprs[expr];
  const usize count = args.size() + (receiver.has_value() ? 1 : 0);
  if (count != params.size()) {
    internal(node.span, "summary call arity");
    return Val{size_one, error_type(), false, false};
  }
  // The row the dependency's build wrote for this item, which the
  // summary carried with it. The callee's own item is exact, which a
  // name cannot be where two impls carry one; a name is the fallback.
  const analyzer::SummarySymbol* match = nullptr;
  if (module < pkg.tree.modules.size()) {
    for (const analyzer::SummarySymbol& entry :
         pkg.tree.modules[module]->summary_symbols) {
      if (item.is_valid() && entry.item == item) {
        match = &entry;
        break;
      }
      if (match == nullptr && strings.get(entry.name) == name) {
        match = &entry;
      }
    }
  }
  // A body the summary carries: the call clones the definition-site
  // body the pass merges from the dependency's storage. A
  // row with a symbol is concrete code the linker resolves instead.
  if (match != nullptr && match->function.is_valid() &&
      match->symbol == str::INVALID_STRING_POOL_ID) {
    return lower_carried_call(expr, params, ret, module, args, receiver,
                              type_args, *match);
  }
  const std::string_view symbol =
      match == nullptr ? std::string_view{} : strings.get(match->symbol);
  if (symbol.empty()) {
    internal(node.span, "summary call without a symbol");
    return Val{size_one, error_type(), false, false};
  }
  // The declaration names the symbol as it stands; the parameter shapes
  // are the external table's, which unwrap to the plain value the
  // callee's own artifact takes.
  const std::vector<ir::TypeIdx> declared(params.begin(), params.end());
  const ir::ExternalFunctionIdx callee =
      declare_external(symbol, ret, declared);
  if (!callee.is_valid()) {
    return Val{size_one, error_type(), false, false};
  }
  std::vector<ir::OperandIdx> ops;
  ops.push_back(builder.operand(ir::Operand::from_external_function(
      callee, builder.primitive(ir::TypeTag::Function))));
  usize at = 0;
  if (receiver.has_value()) {
    ops.push_back(arg_for(*receiver, params[0]));
    at = 1;
  }
  for (usize i = 0; i < args.size(); ++i) {
    Val arg = lower_moved(args[i], &params[at + i]);
    if (failed || terminated_cur()) {
      return stopped_value();
    }
    // The argument crosses as the value the callee takes, the same way
    // a C entry point's does.
    ops.push_back(arg_for(arg, params[at + i]));
  }
  const ir::RegisterIdx result = ret == builder.primitive(ir::TypeTag::Void)
                                     ? ir::RegisterIdx(base::INVALID_IDX)
                                     : emit(ir::Opcode::Call, ret, ops);
  if (failed) {
    return Val{size_one, error_type(), false, false};
  }
  if (!result.is_valid()) {
    return Val{size_one, error_type(), false, false};
  }
  return Val{to_operand(result, ret), ret, false, false};
}

// A call to a generic body a summary carries: the body is the
// definition-site form the pass merges from the dependency's storage,
// and the call records the body with the arguments the use settled, so
// the specialization clones it beside this package's own code
Val Lowerer::lower_carried_call(ast::ExprIdx expr,
                                std::span<const ir::TypeIdx> params,
                                ir::TypeIdx ret,
                                u32 module,
                                std::span<const ast::ExprIdx> args,
                                std::optional<Val> receiver,
                                const std::vector<ir::TypeIdx>& type_args,
                                const analyzer::SummarySymbol& entry) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ir::FunctionIdx source = merge_summary_function(module, entry.function);
  if (!source.is_valid() || failed) {
    internal(node.span, "a carried generic body did not merge");
    return stopped_value();
  }
  // The declaration's types with the arguments settled: the arguments
  // lower into the parameter types the clone takes, and the result is
  // what the use returns.
  std::vector<ir::TypeIdx> settled;
  settled.reserve(params.size());
  for (const ir::TypeIdx param : params) {
    settled.push_back(substitute_type(param, type_args));
  }
  const ir::TypeIdx settled_ret = substitute_type(ret, type_args);
  const ir::ParametricCalleeIdx callee = parametric_callee_record(
      ir::ParametricCalleeKind::Generic, source, str::INVALID_STRING_POOL_ID,
      str::INVALID_STRING_POOL_ID, type_args);
  if (failed || !callee.is_valid()) {
    return stopped_value();
  }
  // The places this call lends to the callee: a value it keeps can land
  // in any of them, so it has to outlive them.
  std::vector<ir::OperandIdx> ops;
  ops.reserve(settled.size());
  usize at = 0;
  if (receiver.has_value()) {
    ops.push_back(arg_for(*receiver, settled[0]));
    at = 1;
  }
  // The declaration the summary named: a dispatch keeps what its
  // implementations keep, and the caller's summary asks by this item.
  if (!lower_call_arguments(args,
                            std::span<const ir::TypeIdx>(settled).subspan(at),
                            {}, std::nullopt, ops, entry.item, at)) {
    return stopped_value();
  }
  return emit_parametric_call(ops, settled, settled_ret, callee, node.span);
}

// An `extern "C"` call: the declaration names the symbol the linker
// resolves, arguments pass by value, and the opt-in was checked at the
// call site.
Val Lowerer::lower_extern_call(ast::ExprIdx expr,
                               const analyzer::CheckedModule::FnSig& sig) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprCall& call = node.payload.get<ast::ExprCall>();
  if (call.args.size() != sig.params.size()) {
    internal(node.span, "extern call arity");
    return Val{size_one, error_type(), false, false};
  }
  const ir::ExternalFunctionIdx ext =
      declare_external(sig.name, sig.ret, sig.params);
  if (!ext.is_valid()) {
    return Val{size_one, error_type(), false, false};
  }
  std::vector<ir::OperandIdx> ops;
  ops.push_back(builder.operand(ir::Operand::from_external_function(
      ext, builder.primitive(ir::TypeTag::Function))));
  for (usize i = 0; i < call.args.size(); ++i) {
    Val arg = lower_moved(call.args[i], &sig.params[i]);
    if (failed || terminated_cur()) {
      return stopped_value();
    }
    ops.push_back(arg_for(arg, sig.params[i]));
  }
  if (tag_of(sig.ret) == ir::TypeTag::Void) {
    emit_void(ir::Opcode::Call, ops);
    return Val{size_one, sig.ret, false, false};
  }
  const ir::RegisterIdx dst = emit(ir::Opcode::Call, sig.ret, ops);
  return Val{to_operand(dst, sig.ret), sig.ret, false, false};
}

Val Lowerer::lower_intrinsic_call(ast::ExprIdx expr,
                                  const analyzer::CheckedModule::FnSig& sig,
                                  const std::vector<ir::TypeIdx>& type_args) {
  const std::string_view name = sig.name;
  if (name == "panic") {
    return lower_panic(expr);
  }
  if (name == "sys_write") {
    return lower_sys_write_intrinsic(expr, sig, type_args);
  }
  if (name == "sys_read") {
    return lower_sys_read_intrinsic(expr, sig, type_args);
  }
  if (name == "memcopy_bytes") {
    return lower_memcopy_bytes_intrinsic(expr, sig, type_args);
  }
  if (name == "swap") {
    return lower_swap_intrinsic(expr, sig, type_args);
  }
  if (name == "memset") {
    return lower_memset_intrinsic(expr, sig, type_args);
  }
  if (name == "drop_in_place") {
    return lower_drop_in_place_intrinsic(expr, sig, type_args);
  }
  if (name == "slice_at") {
    return lower_slice_at_intrinsic(expr, sig, type_args);
  }
  if (name == "slice_at_mut") {
    return lower_slice_at_mut_intrinsic(expr, sig, type_args);
  }
  if (name == "read") {
    return lower_read_intrinsic(expr, sig, type_args);
  }
  if (name == "environ_exists" || name == "environ_value") {
    return lower_environ_intrinsic(expr, sig, type_args);
  }
  if (name == "arg_count" || name == "arg_ptr" || name == "environ_entry") {
    // The intrinsic name is the source spelling; the runtime item it
    // answers lives in the sys namespace.
    const std::string_view item = name == "arg_count" ? "sys::arg_count"
                                  : name == "arg_ptr" ? "sys::arg_ptr"
                                                      : "sys::environ_entry";
    return lower_runtime_access_intrinsic(expr, sig, item);
  }
  if (name == "str_len" || name == "str_byte" || name == "str_slice") {
    return lower_str_intrinsic(expr, name);
  }
  if (name == "elem_ptr" || name == "elem_ref" || name == "ptr_offset" ||
      name == "ptr_offset_mut") {
    return lower_elem_ptr_intrinsic(expr, sig, type_args);
  }
  if (name == "uninit_write" || name == "uninit_assume" ||
      name == "uninit_ref") {
    return lower_uninit_intrinsic(expr, sig, type_args);
  }
  if (name == "size_of" || name == "align_of") {
    return lower_size_of_intrinsic(expr, sig, type_args);
  }
  if (name == "wrapping_add" || name == "wrapping_sub" ||
      name == "wrapping_mul") {
    return lower_wrapping_intrinsic(expr, sig, type_args);
  }
  if (name == "alloc" || name == "dealloc") {
    return lower_alloc_intrinsic(expr, sig, type_args);
  }
  if (name == "alloc_bytes" || name == "dealloc_bytes") {
    return lower_alloc_bytes_intrinsic(expr, sig);
  }
  if (name == "slice_len") {
    return lower_slice_len_intrinsic(expr, sig, type_args);
  }
  if (name == "slice_ptr" || name == "slice_ptr_mut") {
    return lower_slice_ptr_intrinsic(expr, sig, type_args);
  }
  if (name == "slice_from_parts" || name == "slice_from_parts_mut") {
    return lower_slice_from_parts_intrinsic(expr, sig, type_args);
  }
  if (name == "str_from_parts") {
    return lower_str_from_parts_intrinsic(expr, sig, type_args);
  }
  if (name == "str_bytes") {
    return lower_str_bytes_intrinsic(expr, sig, type_args);
  }
  if (name == "char_from_u8_unchecked" || name == "rune_from_u32_unchecked") {
    return lower_scalar_from_parts_intrinsic(expr, sig, type_args);
  }
  if (name == "debug_assert") {
    return lower_debug_assert_intrinsic(expr, sig);
  }
  if (name == "trap") {
    return lower_trap_intrinsic(expr);
  }
  if (name == "file" || name == "line" || name == "column") {
    return lower_position_intrinsic(expr, name);
  }
  internal(ast.exprs[expr].span, "unknown intrinsic");
  return Val{size_one, error_type(), false, false};
}

Val Lowerer::lower_sys_write_intrinsic(
    ast::ExprIdx expr,
    const analyzer::CheckedModule::FnSig& sig,
    const std::vector<ir::TypeIdx>& /*type_args*/) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprCall& call = node.payload.get<ast::ExprCall>();
  if (call.args.size() != 2) {
    internal(node.span, "intrinsic arity");
    return Val{size_one, error_type(), false, false};
  }
  Val fd = lower_expr(call.args[0], &sig.params[0]);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  Val buf = lower_expr(call.args[1], &sig.params[1]);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  const Val material = materialize(buf);
  const ir::TypeIdx ptr_ty = builder.primitive(ir::TypeTag::Ptr);
  const ir::TypeIdx usize_ty = usize_type();
  ir::OperandIdx bytes = ir::OperandIdx::invalid();
  ir::OperandIdx len = ir::OperandIdx::invalid();
  if (!slice_parts(material, bytes, len)) {
    internal(node.span, "sys_write buffer is not a slice");
    return Val{size_one, error_type(), false, false};
  }
  const ir::TypeIdx i64_ty = builder.primitive(ir::TypeTag::I64);
  const ir::ExternalFunctionIdx ext =
      declare_external(symbol::runtime_symbol("sys::write"), i64_ty,
                       {builder.primitive(ir::TypeTag::I32), ptr_ty, usize_ty});
  const ir::RegisterIdx dst =
      emit(ir::Opcode::Call, i64_ty,
           {builder.operand(ir::Operand::from_external_function(
                ext, builder.primitive(ir::TypeTag::Function))),
            use_value(fd), bytes, len});
  if (failed) {
    return Val{size_one, error_type(), false, false};
  }
  return Val{to_operand(dst, i64_ty), i64_ty, false, false};
}

Val Lowerer::lower_sys_read_intrinsic(
    ast::ExprIdx expr,
    const analyzer::CheckedModule::FnSig& sig,
    const std::vector<ir::TypeIdx>& /*type_args*/) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprCall& call = node.payload.get<ast::ExprCall>();
  if (call.args.size() != 3) {
    internal(node.span, "intrinsic arity");
    return Val{size_one, error_type(), false, false};
  }
  Val fd = lower_expr(call.args[0], nullptr);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  Val out = lower_expr(call.args[1], &sig.params[1]);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  Val len = lower_expr(call.args[2], &sig.params[2]);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  const ir::TypeIdx ptr_ty = builder.primitive(ir::TypeTag::Ptr);
  const ir::TypeIdx usize_ty = usize_type();
  const ir::TypeIdx i64_ty = builder.primitive(ir::TypeTag::I64);
  const ir::ExternalFunctionIdx ext =
      declare_external(symbol::runtime_symbol("sys::read"), i64_ty,
                       {builder.primitive(ir::TypeTag::I32), ptr_ty, usize_ty});
  const ir::RegisterIdx dst =
      emit(ir::Opcode::Call, i64_ty,
           {builder.operand(ir::Operand::from_external_function(
                ext, builder.primitive(ir::TypeTag::Function))),
            use_value(fd), arg_for(out, sig.params[1]),
            arg_for(len, sig.params[2])});
  if (failed) {
    return Val{size_one, error_type(), false, false};
  }
  return Val{to_operand(dst, i64_ty), i64_ty, false, false};
}
Val Lowerer::lower_memcopy_bytes_intrinsic(
    ast::ExprIdx expr,
    const analyzer::CheckedModule::FnSig& /*sig*/,
    const std::vector<ir::TypeIdx>& /*type_args*/) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprCall& call = node.payload.get<ast::ExprCall>();
  if (call.args.size() != 3) {
    internal(node.span, "intrinsic arity");
    return Val{size_one, error_type(), false, false};
  }
  Val dst = lower_expr(call.args[0], nullptr);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  Val src = lower_expr(call.args[1], nullptr);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  Val len = lower_expr(call.args[2], nullptr);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  emit_void(ir::Opcode::Memcopy,
            {use_value(dst), use_value(src), use_value(len)});
  return Val{size_one, builder.primitive(ir::TypeTag::Void), false, false};
}

Val Lowerer::lower_memset_intrinsic(
    ast::ExprIdx expr,
    const analyzer::CheckedModule::FnSig& /*sig*/,
    const std::vector<ir::TypeIdx>& type_args) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprCall& call = node.payload.get<ast::ExprCall>();
  if (call.args.size() != 3 || type_args.size() != 1) {
    internal(node.span, "intrinsic arity");
    return Val{size_one, error_type(), false, false};
  }
  Val dst = lower_expr(call.args[0], nullptr);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  Val byte = lower_expr(call.args[1], nullptr);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  Val count = lower_expr(call.args[2], nullptr);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  // The intrinsic counts elements; the opcode fills bytes. The layout
  // of the element type answers the conversion at compile time.
  const ir::RegisterIdx width =
      emit_type_query(ir::Opcode::TypeSizeOf, type_args[0]);
  if (failed) {
    return stopped_value();
  }
  const ir::RegisterIdx bytes =
      emit(ir::Opcode::IntMul, usize_type(),
           {use_value(count), to_operand(width, usize_type())});
  if (failed) {
    return stopped_value();
  }
  emit_void(ir::Opcode::Memset,
            {use_value(dst), use_value(byte), to_operand(bytes, usize_type())});
  return Val{size_one, builder.primitive(ir::TypeTag::Void), false, false};
}

Val Lowerer::lower_drop_in_place_intrinsic(
    ast::ExprIdx expr,
    const analyzer::CheckedModule::FnSig& /*sig*/,
    const std::vector<ir::TypeIdx>& type_args) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprCall& call = node.payload.get<ast::ExprCall>();
  if (call.args.size() != 1 || type_args.size() != 1) {
    internal(node.span, "intrinsic arity");
    return Val{size_one, error_type(), false, false};
  }
  Val ptr = lower_expr(call.args[0], nullptr);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  const Val material = materialize(ptr);
  // The end runs wherever the pass visits this point; the pointer is
  // the caller's guarantee that the value is there.
  record_drop_in_place(material.op, type_args[0], node.span);
  return Val{size_one, builder.primitive(ir::TypeTag::Void), false, false};
}

Val Lowerer::lower_slice_at_intrinsic(
    ast::ExprIdx expr,
    const analyzer::CheckedModule::FnSig& sig,
    const std::vector<ir::TypeIdx>& /*type_args*/) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprCall& call = node.payload.get<ast::ExprCall>();
  if (call.args.size() != 2) {
    internal(node.span, "intrinsic arity");
    return Val{size_one, error_type(), false, false};
  }
  Val s = lower_expr(call.args[0], nullptr);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  Val index = lower_expr(call.args[1], &sig.params[1]);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  const Val material = materialize(s);
  ir::OperandIdx bytes = ir::OperandIdx::invalid();
  ir::OperandIdx len = ir::OperandIdx::invalid();
  if (!slice_parts(material, bytes, len)) {
    unsupported(node.span, "slice_at receiver");
    return Val{size_one, error_type(), false, false};
  }
  const ir::TypeIdx slice_ty = slice_pointee(material.type);
  const ir::SliceType& shape =
      builder.state().slice_types[builder.state().types[slice_ty].as_slice()];
  const ir::TypeIdx elem_ref = builder.reference_type(shape.element, false);
  const ir::RegisterIdx element =
      emit(ir::Opcode::ElemOffset, elem_ref, {bytes, use_value(index)});
  if (failed) {
    return Val{size_one, error_type(), false, false};
  }
  return Val{to_operand(element, elem_ref), elem_ref, false, false};
}

Val Lowerer::lower_slice_at_mut_intrinsic(
    ast::ExprIdx expr,
    const analyzer::CheckedModule::FnSig& sig,
    const std::vector<ir::TypeIdx>& /*type_args*/) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprCall& call = node.payload.get<ast::ExprCall>();
  if (call.args.size() != 2) {
    internal(node.span, "intrinsic arity");
    return Val{size_one, error_type(), false, false};
  }
  Val s = lower_expr(call.args[0], nullptr);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  Val index = lower_expr(call.args[1], &sig.params[1]);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  const Val material = materialize(s);
  ir::OperandIdx bytes = ir::OperandIdx::invalid();
  ir::OperandIdx len = ir::OperandIdx::invalid();
  if (!slice_parts(material, bytes, len)) {
    unsupported(node.span, "slice_at_mut receiver");
    return Val{size_one, error_type(), false, false};
  }
  const ir::TypeIdx slice_ty = slice_pointee(material.type);
  const ir::SliceType& shape =
      builder.state().slice_types[builder.state().types[slice_ty].as_slice()];
  const ir::TypeIdx elem_ref = builder.reference_type(shape.element, true);
  const ir::RegisterIdx element =
      emit(ir::Opcode::ElemOffset, elem_ref, {bytes, use_value(index)});
  if (failed) {
    return Val{size_one, error_type(), false, false};
  }
  return Val{to_operand(element, elem_ref), elem_ref, false, false};
}

Val Lowerer::lower_read_intrinsic(
    ast::ExprIdx expr,
    const analyzer::CheckedModule::FnSig& sig,
    const std::vector<ir::TypeIdx>& /*type_args*/) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprCall& call = node.payload.get<ast::ExprCall>();
  if (call.args.size() != 1) {
    internal(node.span, "intrinsic arity");
    return Val{size_one, error_type(), false, false};
  }
  Val ptr = lower_expr(call.args[0], &sig.params[0]);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  const Val material = materialize(ptr);
  const ir::RegisterIdx value = emit(ir::Opcode::Load, sig.ret, {material.op});
  if (failed) {
    return Val{size_one, error_type(), false, false};
  }
  return Val{to_operand(value, sig.ret), sig.ret, false, false};
}

// The runtime accessors the process hands over: the argument count,
// one argument's bytes, one environment entry's bytes. The declaration
// carries the shape, and the runtime symbol answers the call.
Val Lowerer::lower_runtime_access_intrinsic(
    ast::ExprIdx expr,
    const analyzer::CheckedModule::FnSig& sig,
    const std::string_view name) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprCall& call = node.payload.get<ast::ExprCall>();
  if (call.args.size() != sig.params.size()) {
    internal(node.span, "intrinsic arity");
    return Val{size_one, error_type(), false, false};
  }
  std::vector<ir::OperandIdx> ops;
  ops.push_back(builder.operand(ir::Operand::from_external_function(
      declare_external(symbol::runtime_symbol(name), sig.ret, sig.params),
      builder.primitive(ir::TypeTag::Function))));
  for (usize i = 0; i < call.args.size(); ++i) {
    Val arg = lower_moved(call.args[i], &sig.params[i]);
    if (failed || terminated_cur()) {
      return stopped_value();
    }
    ops.push_back(arg_for(arg, sig.params[i]));
  }
  if (tag_of(sig.ret) == ir::TypeTag::Void) {
    emit_void(ir::Opcode::Call, ops);
    return Val{size_one, sig.ret, false, false};
  }
  const ir::RegisterIdx dst = emit(ir::Opcode::Call, sig.ret, ops);
  return Val{to_operand(dst, sig.ret), sig.ret, false, false};
}

// The environment lookups: one asks whether a variable is set, the
// other asks for its bytes. Both are answered by the runtime against
// what the platform handed the process.
Val Lowerer::lower_environ_intrinsic(
    ast::ExprIdx expr,
    const analyzer::CheckedModule::FnSig& sig,
    const std::vector<ir::TypeIdx>& /*type_args*/) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprCall& call = node.payload.get<ast::ExprCall>();
  if (call.args.size() != 1) {
    internal(node.span, "intrinsic arity");
    return Val{size_one, error_type(), false, false};
  }
  Val name = lower_expr(call.args[0], &sig.params[0]);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  const bool exists = std::string_view(sig.name) == "environ_exists";
  const ir::ExternalFunctionIdx ext =
      exists ? declare_external(symbol::runtime_symbol("sys::environ_exists"),
                                sig.ret, {sig.params[0]})
             : declare_external(symbol::runtime_symbol("sys::environ_value"),
                                sig.ret, {sig.params[0]});
  const ir::RegisterIdx dst =
      emit(ir::Opcode::Call, sig.ret,
           {builder.operand(ir::Operand::from_external_function(
                ext, builder.primitive(ir::TypeTag::Function))),
            arg_for(name, sig.params[0])});
  if (failed) {
    return Val{size_one, error_type(), false, false};
  }
  return Val{to_operand(dst, sig.ret), sig.ret, false, false};
}

Val Lowerer::lower_elem_ptr_intrinsic(
    ast::ExprIdx expr,
    const analyzer::CheckedModule::FnSig& sig,
    const std::vector<ir::TypeIdx>& /*type_args*/) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprCall& call = node.payload.get<ast::ExprCall>();
  if (call.args.size() != 2) {
    internal(node.span, "intrinsic arity");
    return Val{size_one, error_type(), false, false};
  }
  std::vector<ir::OperandIdx> args;
  for (usize i = 0; i < 2; ++i) {
    Val arg = lower_moved(call.args[i], &sig.params[i]);
    if (failed || terminated_cur()) {
      return stopped_value();
    }
    args.push_back(arg_for(arg, sig.params[i]));
  }
  const ir::RegisterIdx result = emit(ir::Opcode::ElemOffset, sig.ret, args);
  if (failed) {
    return Val{size_one, error_type(), false, false};
  }
  return Val{to_operand(result, sig.ret), sig.ret, false, false};
}

Val Lowerer::lower_uninit_intrinsic(
    ast::ExprIdx expr,
    const analyzer::CheckedModule::FnSig& sig,
    const std::vector<ir::TypeIdx>& /*type_args*/) {
  const std::string_view name = sig.name;
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprCall& call = node.payload.get<ast::ExprCall>();
  const usize arity = name == "uninit_write" ? 2 : 1;
  if (call.args.size() != arity) {
    internal(node.span, "intrinsic arity");
    return Val{size_one, error_type(), false, false};
  }
  Val slot = lower_expr(call.args[0], &sig.params[0]);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  const ir::OperandIdx slot_op = arg_for(slot, sig.params[0]);
  if (name == "uninit_assume" || name == "uninit_ref") {
    // The wrapper is representation-transparent, so releasing the
    // value is a relabel of the same address.
    const ir::RegisterIdx held = emit(ir::Opcode::TypeCast, sig.ret, {slot_op});
    if (failed) {
      return Val{size_one, error_type(), false, false};
    }
    return Val{to_operand(held, sig.ret), sig.ret, false, false};
  }
  Val value = lower_moved(call.args[1], &sig.params[1]);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  // A zero-sized value has no bytes to place: the placeholder the IR
  // carries for one must not reach a slot whose storage is zero bytes
  // wide, so the store drops the same way a struct-field store does.
  if (!is_zst(value.type)) {
    emit_void(ir::Opcode::Store, {use_value(value), slot_op});
  }
  return Val{size_one, builder.primitive(ir::TypeTag::Void), false, false};
}

Val Lowerer::lower_size_of_intrinsic(
    ast::ExprIdx expr,
    const analyzer::CheckedModule::FnSig& sig,
    const std::vector<ir::TypeIdx>& type_args) {
  const std::string_view name = sig.name;
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprCall& call = node.payload.get<ast::ExprCall>();
  if (!call.args.empty() || type_args.size() != 1) {
    internal(node.span, "intrinsic arity");
    return Val{size_one, error_type(), false, false};
  }
  if (name == "size_of" && is_zst(type_args[0])) {
    return Val{imm_from_u64(ir::TypeTag::Usize, usize_type(), 0), usize_type(),
               false, false};
  }
  const ir::RegisterIdx measured = emit_type_query(
      name == "size_of" ? ir::Opcode::TypeSizeOf : ir::Opcode::TypeAlignOf,
      type_args[0]);
  if (failed) {
    return Val{size_one, error_type(), false, false};
  }
  return Val{to_operand(measured, usize_type()), usize_type(), false, false};
}

Val Lowerer::lower_wrapping_intrinsic(
    ast::ExprIdx expr,
    const analyzer::CheckedModule::FnSig& sig,
    const std::vector<ir::TypeIdx>& type_args) {
  const std::string_view name = sig.name;
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprCall& call = node.payload.get<ast::ExprCall>();
  if (call.args.size() != 2 || type_args.size() != 1) {
    internal(node.span, "intrinsic arity");
    return Val{size_one, error_type(), false, false};
  }
  const ir::TypeIdx type = type_args[0];
  Val left = lower_expr(call.args[0], &type);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  Val right = lower_expr(call.args[1], &type);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  const ir::Opcode op = name == "wrapping_add"   ? ir::Opcode::IntAddWrap
                        : name == "wrapping_sub" ? ir::Opcode::IntSubWrap
                                                 : ir::Opcode::IntMulWrap;
  const ir::RegisterIdx result =
      emit(op, type, {use_value(left), use_value(right)});
  if (failed) {
    return Val{size_one, error_type(), false, false};
  }
  return Val{to_operand(result, type), type, false, false};
}

// Byte-level allocation: the arguments are the byte count and the
// alignment themselves, so there is no element type to query. The
// runtime symbol is the one the typed `alloc<T>` reaches; only the
// caller's arithmetic differs. The block travels as a slice, and its
// len is the size the runtime granted.
Val Lowerer::lower_alloc_bytes_intrinsic(
    ast::ExprIdx expr,
    const analyzer::CheckedModule::FnSig& sig) {
  const std::string_view name = sig.name;
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprCall& call = node.payload.get<ast::ExprCall>();
  // `alloc_bytes` takes the layout's two halves; `dealloc_bytes` takes
  // the block, whose len carries the size back, and the alignment it
  // was reserved at.
  if (call.args.size() != 2) {
    internal(node.span, "intrinsic arity");
    return Val{size_one, error_type(), false, false};
  }
  const ir::TypeIdx ptr_ty = builder.primitive(ir::TypeTag::Ptr);
  const ir::TypeIdx usize_ty = usize_type();
  Val first = lower_moved(call.args[0], &sig.params[0]);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  Val second = lower_moved(call.args[1], &sig.params[1]);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  if (name == "dealloc_bytes") {
    const Val material = materialize(first);
    ir::OperandIdx bytes = ir::OperandIdx::invalid();
    ir::OperandIdx len = ir::OperandIdx::invalid();
    if (!slice_parts(material, bytes, len)) {
      internal(node.span, "dealloc_bytes block is not a slice");
      return Val{size_one, error_type(), false, false};
    }
    // The runtime counts bytes: the pointer, the block's size, and the
    // alignment it was reserved at.
    const ir::ExternalFunctionIdx ext = declare_external(
        symbol::runtime_symbol("dealloc"), builder.primitive(ir::TypeTag::Void),
        {ptr_ty, usize_ty, usize_ty});
    emit_void(ir::Opcode::Call,
              {builder.operand(ir::Operand::from_external_function(
                   ext, builder.primitive(ir::TypeTag::Function))),
               bytes, len, use_value(second)});
    return Val{size_one, builder.primitive(ir::TypeTag::Void), false, false};
  }
  const ir::ExternalFunctionIdx ext = declare_external(
      symbol::runtime_symbol("alloc"), ptr_ty, {usize_ty, usize_ty});
  const ir::RegisterIdx result =
      emit(ir::Opcode::Call, ptr_ty,
           {builder.operand(ir::Operand::from_external_function(
                ext, builder.primitive(ir::TypeTag::Function))),
            use_value(first), use_value(second)});
  if (failed) {
    return Val{size_one, error_type(), false, false};
  }
  // The declared return is `&mut [MaybeUninit<u8>]`, checked where the
  // intrinsic was declared; the pointer the runtime handed back is the
  // block's first byte and the granted count is the len.
  return build_slice_value(to_operand(result, ptr_ty), use_value(first),
                           sig.ret, node.span);
}

// Exchanges the values two places hold through one temporary: each
// referent is initialized before, during, and after, which is what the
// checker's refusal to move out of a field behind `&mut self` asks a
// container's grow step to lean on.
Val Lowerer::lower_swap_intrinsic(ast::ExprIdx expr,
                                  const analyzer::CheckedModule::FnSig& sig,
                                  const std::vector<ir::TypeIdx>& type_args) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprCall& call = node.payload.get<ast::ExprCall>();
  if (call.args.size() != 2 || type_args.size() != 1) {
    internal(node.span, "intrinsic arity");
    return Val{size_one, error_type(), false, false};
  }
  Val left = lower_expr(call.args[0], &sig.params[0]);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  Val right = lower_expr(call.args[1], &sig.params[1]);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  if (is_zst(type_args[0])) {
    return Val{size_one, builder.primitive(ir::TypeTag::Void), false, false};
  }
  // The places cross as raw pointers: the exchange is byte traffic,
  // and the cast is the one the sources spell `place as *mut T`.
  const ir::TypeIdx referent =
      builder.ref_types()[builder.types()[sig.params[0].idx].as_ref()].pointee;
  const ir::TypeIdx left_ptr_ty = builder.raw_pointer_type(referent, true);
  const ir::TypeIdx right_ptr_ty = builder.raw_pointer_type(referent, true);
  const ir::TypeIdx temp_ptr_ty = builder.raw_pointer_type(type_args[0], true);
  const ir::RegisterIdx width =
      emit_type_query(ir::Opcode::TypeSizeOf, type_args[0]);
  if (failed) {
    return stopped_value();
  }
  const ir::OperandIdx bytes = to_operand(width, usize_type());
  const ir::OperandIdx left_ptr = to_operand(
      emit(ir::Opcode::TypeCast, left_ptr_ty, {use_value(left)}), left_ptr_ty);
  const ir::OperandIdx right_ptr =
      to_operand(emit(ir::Opcode::TypeCast, right_ptr_ty, {use_value(right)}),
                 right_ptr_ty);
  // The temporary holds the first value while the second crosses, so
  // no place is ever uninitialized mid-swap.
  const ir::RegisterIdx temp =
      emit(ir::Opcode::Alloca, type_args[0], {size_one});
  const ir::OperandIdx temp_ptr = to_operand(temp, temp_ptr_ty);
  emit_void(ir::Opcode::Memcopy, {temp_ptr, left_ptr, bytes});
  emit_void(ir::Opcode::Memcopy, {left_ptr, right_ptr, bytes});
  emit_void(ir::Opcode::Memcopy, {right_ptr, temp_ptr, bytes});
  return Val{size_one, builder.primitive(ir::TypeTag::Void), false, false};
}

Val Lowerer::lower_alloc_intrinsic(ast::ExprIdx expr,
                                   const analyzer::CheckedModule::FnSig& sig,
                                   const std::vector<ir::TypeIdx>& type_args) {
  const std::string_view name = sig.name;
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprCall& call = node.payload.get<ast::ExprCall>();
  const usize arity = name == "alloc" ? 1 : 2;
  if (call.args.size() != arity || type_args.size() != 1) {
    internal(node.span, "intrinsic arity");
    return Val{size_one, error_type(), false, false};
  }
  const ir::TypeIdx ptr_ty = builder.primitive(ir::TypeTag::Ptr);
  const ir::TypeIdx usize_ty = usize_type();
  std::vector<ir::OperandIdx> args;
  for (usize i = 0; i < arity; ++i) {
    Val arg = lower_moved(call.args[i], &sig.params[i]);
    if (failed || terminated_cur()) {
      return stopped_value();
    }
    args.push_back(arg_for(arg, sig.params[i]));
  }
  if (name == "dealloc") {
    // The runtime counts bytes; the compiler supplies the element
    // size and alignment it reserved them at.
    const ir::RegisterIdx bytes =
        emit_type_query(ir::Opcode::TypeSizeOf, type_args[0]);
    const ir::RegisterIdx align =
        emit_type_query(ir::Opcode::TypeAlignOf, type_args[0]);
    if (failed) {
      return Val{size_one, error_type(), false, false};
    }
    const ir::RegisterIdx total = emit(ir::Opcode::IntMul, usize_ty,
                                       {to_operand(bytes, usize_ty), args[1]});
    if (failed) {
      return Val{size_one, error_type(), false, false};
    }
    const ir::ExternalFunctionIdx ext = declare_external(
        symbol::runtime_symbol("dealloc"), builder.primitive(ir::TypeTag::Void),
        {ptr_ty, usize_ty, usize_ty});
    emit_void(
        ir::Opcode::Call,
        {builder.operand(ir::Operand::from_external_function(
             ext, builder.primitive(ir::TypeTag::Function))),
         args[0], to_operand(total, usize_ty), to_operand(align, usize_ty)});
    return Val{size_one, builder.primitive(ir::TypeTag::Void), false, false};
  }
  const ir::RegisterIdx labelled =
      emit_heap_alloc(type_args[0], sig.ret, args[0], node.span);
  if (failed) {
    return Val{size_one, error_type(), false, false};
  }
  return Val{to_operand(labelled, sig.ret), sig.ret, false, false};
}

// The slice's address half. The fat value carries the pointer and the
// len together; reading the pointer out leaves the len where it is,
// and an empty slice's dangling base reads out the same way.
Val Lowerer::lower_slice_ptr_intrinsic(
    ast::ExprIdx expr,
    const analyzer::CheckedModule::FnSig& sig,
    const std::vector<ir::TypeIdx>& type_args) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprCall& call = node.payload.get<ast::ExprCall>();
  if (call.args.size() != 1 || type_args.size() != 1) {
    internal(node.span, "intrinsic arity");
    return Val{size_one, error_type(), false, false};
  }
  Val receiver = lower_moved(call.args[0], &sig.params[0]);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  const Val material = materialize(receiver);
  ir::OperandIdx bytes = ir::OperandIdx::invalid();
  ir::OperandIdx len = ir::OperandIdx::invalid();
  if (!slice_parts(material, bytes, len)) {
    internal(node.span, "slice_ptr over a non-slice");
    return Val{size_one, error_type(), false, false};
  }
  return Val{bytes, sig.ret, false, false};
}

Val Lowerer::lower_slice_len_intrinsic(
    ast::ExprIdx expr,
    const analyzer::CheckedModule::FnSig& sig,
    const std::vector<ir::TypeIdx>& type_args) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprCall& call = node.payload.get<ast::ExprCall>();
  if (call.args.size() != 1 || type_args.size() != 1) {
    internal(node.span, "intrinsic arity");
    return Val{size_one, error_type(), false, false};
  }
  Val receiver = lower_moved(call.args[0], &sig.params[0]);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  const Val material = materialize(receiver);
  ir::OperandIdx bytes = ir::OperandIdx::invalid();
  ir::OperandIdx len = ir::OperandIdx::invalid();
  if (!slice_parts(material, bytes, len)) {
    return Val{size_one, error_type(), false, false};
  }
  return Val{len, usize_type(), false, false};
}

Val Lowerer::lower_slice_from_parts_intrinsic(
    ast::ExprIdx expr,
    const analyzer::CheckedModule::FnSig& sig,
    const std::vector<ir::TypeIdx>& type_args) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprCall& call = node.payload.get<ast::ExprCall>();
  if (call.args.size() != 2 || type_args.size() != 1) {
    internal(node.span, "intrinsic arity");
    return Val{size_one, error_type(), false, false};
  }
  Val ptr = lower_expr(call.args[0], &sig.params[0]);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  Val len = lower_expr(call.args[1], &sig.params[1]);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  return build_slice_value(use_value(ptr), use_value(len), sig.ret, node.span);
}

Val Lowerer::lower_str_bytes_intrinsic(
    ast::ExprIdx expr,
    const analyzer::CheckedModule::FnSig& sig,
    const std::vector<ir::TypeIdx>& /*type_args*/) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprCall& call = node.payload.get<ast::ExprCall>();
  if (call.args.size() != 1) {
    internal(node.span, "intrinsic arity");
    return Val{size_one, error_type(), false, false};
  }
  Val text = lower_expr(call.args[0], &sig.params[0]);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  const Val material = materialize(text);
  ir::OperandIdx bytes = ir::OperandIdx::invalid();
  ir::OperandIdx len = ir::OperandIdx::invalid();
  if (!str_parts(material, bytes, len)) {
    return Val{size_one, error_type(), false, false};
  }
  return build_slice_value(bytes, len, sig.ret, node.span);
}

Val Lowerer::lower_str_from_parts_intrinsic(
    ast::ExprIdx expr,
    const analyzer::CheckedModule::FnSig& /*sig*/,
    const std::vector<ir::TypeIdx>& /*type_args*/) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprCall& call = node.payload.get<ast::ExprCall>();
  if (call.args.size() != 2) {
    internal(node.span, "intrinsic arity");
    return Val{size_one, error_type(), false, false};
  }
  Val ptr = lower_expr(call.args[0], nullptr);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  Val len = lower_expr(call.args[1], nullptr);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  const ir::TypeIdx str_ty = builder.primitive(ir::TypeTag::Str);
  const ir::TypeIdx ptr_ty = builder.primitive(ir::TypeTag::Ptr);
  const ir::TypeIdx usize_ty = usize_type();
  const ir::RegisterIdx addr = emit(ir::Opcode::Alloca, str_ty, {size_one});
  const ir::RegisterIdx field0 =
      emit(ir::Opcode::GetElementPtr, ptr_ty,
           {to_operand(addr, str_ty), zero_i32, index_operand(0)});
  emit_void(ir::Opcode::Store, {use_value(ptr), to_operand(field0, ptr_ty)});
  const ir::RegisterIdx field1 =
      emit(ir::Opcode::GetElementPtr, usize_ty,
           {to_operand(addr, str_ty), zero_i32, index_operand(1)});
  emit_void(ir::Opcode::Store, {use_value(len), to_operand(field1, usize_ty)});
  return Val{to_operand(addr, str_ty), str_ty, true, false};
}

Val Lowerer::lower_scalar_from_parts_intrinsic(
    ast::ExprIdx expr,
    const analyzer::CheckedModule::FnSig& /*sig*/,
    const std::vector<ir::TypeIdx>& /*type_args*/) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprCall& call = node.payload.get<ast::ExprCall>();
  if (call.args.size() != 1) {
    internal(node.span, "intrinsic arity");
    return Val{size_one, error_type(), false, false};
  }
  const ir::TypeIdx target = expr_type(expr);
  Val value = lower_expr(call.args[0], nullptr);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  const ir::RegisterIdx cast =
      emit(ir::Opcode::TypeCast, target, {use_value(value)});
  return Val{to_operand(cast, target), target, false, false};
}

ir::TypeIdx Lowerer::usize_type() {
  return builder.primitive(ir::TypeTag::Usize);
}

// Extracts the (bytes, len) pair from a materialized str value.
bool Lowerer::str_parts(Val str,
                        ir::OperandIdx& bytes_out,
                        ir::OperandIdx& len_out) {
  const ir::TypeIdx ptr_ty = builder.primitive(ir::TypeTag::Ptr);
  const ir::TypeIdx usize_ty = usize_type();
  const ir::RegisterIdx bytes =
      emit(ir::Opcode::ExtractValue, ptr_ty, {str.op, index_operand(0)});
  if (failed) {
    return false;
  }
  const ir::RegisterIdx len =
      emit(ir::Opcode::ExtractValue, usize_ty, {str.op, index_operand(1)});
  if (failed) {
    return false;
  }
  bytes_out = to_operand(bytes, ptr_ty);
  len_out = to_operand(len, usize_ty);
  return true;
}

// Advances a byte pointer by an integer offset through int
// arithmetic: GEP only tracks alloca sites, never derived pointers.
ir::OperandIdx Lowerer::advance_ptr(ir::OperandIdx ptr,
                                    ir::OperandIdx offset,
                                    diag::Span span) {
  const ir::TypeIdx usize_ty = usize_type();
  const ir::TypeIdx ptr_ty = builder.primitive(ir::TypeTag::Ptr);
  const ir::RegisterIdx as_int = emit(ir::Opcode::TypeCast, usize_ty, {ptr});
  if (failed) {
    return ir::OperandIdx(base::INVALID_IDX);
  }
  const ir::RegisterIdx sum = emit(ir::Opcode::IntAdd, usize_ty,
                                   {to_operand(as_int, usize_ty), offset});
  if (failed) {
    return ir::OperandIdx(base::INVALID_IDX);
  }
  const ir::RegisterIdx bumped =
      emit(ir::Opcode::TypeCast, ptr_ty, {to_operand(sum, usize_ty)});
  if (failed) {
    return ir::OperandIdx(base::INVALID_IDX);
  }
  (void)span;
  return to_operand(bumped, ptr_ty);
}

// Extracts the (bytes, len) pair from a materialized slice value,
// the fat struct a `&[T]` carries. Mirrors str_parts exactly; the
// borrow checker anchors both fields to the loans the value carries.
bool Lowerer::slice_parts(Val slice,
                          ir::OperandIdx& bytes_out,
                          ir::OperandIdx& len_out) {
  const ir::TypeIdx ptr_ty = builder.primitive(ir::TypeTag::Ptr);
  const ir::TypeIdx usize_ty = usize_type();
  const ir::RegisterIdx bytes =
      emit(ir::Opcode::ExtractValue, ptr_ty, {slice.op, index_operand(0)});
  if (failed) {
    return false;
  }
  const ir::RegisterIdx len =
      emit(ir::Opcode::ExtractValue, usize_ty, {slice.op, index_operand(1)});
  if (failed) {
    return false;
  }
  bytes_out = to_operand(bytes, ptr_ty);
  len_out = to_operand(len, usize_ty);
  return true;
}

// Builds the fat struct for a slice view: an alloca holding the base
// pointer and the length. Stores union the base's loans into the
// value, so the view stays tied to whatever it was taken from.
Val Lowerer::build_slice_value(ir::OperandIdx base,
                               ir::OperandIdx len,
                               ir::TypeIdx ref_ty,
                               diag::Span span) {
  const ir::TypeIdx ptr_ty = builder.primitive(ir::TypeTag::Ptr);
  const ir::TypeIdx usize_ty = usize_type();
  const ir::RegisterIdx addr = emit(ir::Opcode::Alloca, ref_ty, {size_one});
  const ir::RegisterIdx field0 =
      emit(ir::Opcode::GetElementPtr, ptr_ty,
           {to_operand(addr, ref_ty), zero_i32, index_operand(0)});
  emit_void(ir::Opcode::Store, {base, to_operand(field0, ptr_ty)});
  const ir::RegisterIdx field1 =
      emit(ir::Opcode::GetElementPtr, usize_ty,
           {to_operand(addr, ref_ty), zero_i32, index_operand(1)});
  emit_void(ir::Opcode::Store, {len, to_operand(field1, usize_ty)});
  // The fat struct rides by value, matching the parameter convention:
  // a `&[T]` is the pair itself, not a pointer to one.
  const ir::RegisterIdx fat =
      emit(ir::Opcode::Load, ref_ty, {to_operand(addr, ref_ty)});
  (void)span;
  return Val{to_operand(fat, ref_ty), ref_ty, false, false};
}

ir::OperandIdx Lowerer::const_usize(u64 value) {
  const ir::TypeIdx usize_ty = usize_type();
  ir::Immutable imm{.type = usize_ty, .data = {}};
  if (ir::pointer_width_tag(tag_of(usize_ty), width) == ir::TypeTag::U64) {
    imm.data.u64_value = value;
  } else {
    imm.data.u32_value = static_cast<u32>(value);
  }
  return to_operand(builder.immutable(imm), usize_ty);
}

ir::OperandIdx Lowerer::int_operand(u64 value, ir::TypeIdx type) {
  ir::Immutable imm{.type = type, .data = {}};
  if (integer_bits(tag_of(type), width) == 64) {
    imm.data.u64_value = value;
  } else {
    imm.data.u32_value = static_cast<u32>(value);
  }
  return to_operand(builder.immutable(imm), type);
}

bool Lowerer::is_range_type(ir::TypeIdx type) {
  const ir::TypeIdx origin = canonical_type(type);
  if (tag_of(origin) != ir::TypeTag::Struct) {
    return false;
  }
  u32 index = 0;
  return struct_field_index(origin, "start", index) &&
         struct_field_index(origin, "end", index);
}

// The half-open `[start, width)` a range value names. Each endpoint is
// decoded from its `Bound` tag: the tag and payload loads happen
// unconditionally, and `Unbounded` discards the payload with a `select`
// rather than a branch, since its slot is never written. Exactly one of
// the endpoint's value and its limit carries the `+1` that inclusion
// needs; both are the compiler's own glue and wrap, so a
// checked build never aborts on the slot an `Unbounded` endpoint leaves
// unwritten.
bool Lowerer::run_bounds(Val range,
                         ir::OperandIdx len,
                         RunBounds& out,
                         diag::Span span) {
  u32 start_index = 0;
  u32 end_index = 0;
  if (!struct_field_index(range.type, "start", start_index) ||
      !struct_field_index(range.type, "end", end_index)) {
    internal(span, "range without endpoints");
    return false;
  }
  Val start_slot = field_addr(range, "start", span);
  Val end_slot = field_addr(range, "end", span);
  if (failed) {
    return false;
  }
  const ir::TypeIdx bound_ty = canonical_type(start_slot.type);
  u32 included_v = 0;
  u32 excluded_v = 0;
  u32 unbounded_v = 0;
  if (!variant_index(bound_ty, "Included", included_v) ||
      !variant_index(bound_ty, "Excluded", excluded_v) ||
      !variant_index(bound_ty, "Unbounded", unbounded_v)) {
    internal(span, "bound without variants");
    return false;
  }
  const std::vector<ir::TypeIdx> payloads =
      variant_payload(bound_ty, included_v);
  if (payloads.size() != 1) {
    internal(span, "bound arity");
    return false;
  }
  const ir::TypeIdx element = payloads[0];
  const ir::TypeIdx usize_ty = usize_type();
  const ir::TypeIdx boolean = builder.primitive(ir::TypeTag::I1);
  const ir::OperandIdx one = const_usize(1);

  auto require = [&](ir::RegisterIdx good) {
    const ir::BlockIdx ok_block = reserve_block();
    const ir::BlockIdx bad_block = reserve_block();
    emit_cond_br(to_operand(good, boolean), ok_block, bad_block);
    switch_to(bad_block);
    emit_panic(span, str_operand("slice out of bounds"));
    switch_to(ok_block);
  };

  auto decode = [&](Val slot, bool is_start) -> Val {
    const Val tag = load_disc(slot);
    const ir::RegisterIdx is_unbounded = emit(
        ir::Opcode::Eq, boolean, {use_value(tag), disc_operand(unbounded_v)});
    const ir::RegisterIdx is_included = emit(
        ir::Opcode::Eq, boolean, {use_value(tag), disc_operand(included_v)});
    const ir::RegisterIdx is_excluded = emit(
        ir::Opcode::Eq, boolean, {use_value(tag), disc_operand(excluded_v)});
    const ir::RegisterIdx payload_addr =
        enum_field_addr(slot, bound_ty, included_v, 0);
    const ir::RegisterIdx payload =
        emit(ir::Opcode::Load, element, {to_operand(payload_addr, element)});
    if (failed) {
      return Val{size_one, error_type(), false, false};
    }
    Val wide{to_operand(payload, element), element, false, false};
    if (tag_of(element) != tag_of(usize_ty)) {
      const ir::RegisterIdx casted =
          emit(ir::Opcode::TypeCast, usize_ty, {use_value(wide)});
      if (failed) {
        return Val{size_one, error_type(), false, false};
      }
      wide = Val{to_operand(casted, usize_ty), usize_ty, false, false};
    }
    // An included end and an excluded start exclude the element one
    // past the bound, so their value is the bound plus one and the
    // limit is the length; the other spellings put the one on the
    // limit instead. Both adds are the compiler's own glue, and an
    // `Unbounded` endpoint's payload slot is never written, so they
    // wrap: the source asked for neither, and a checked build must not
    // abort on a slot the decode reads and discards.
    const ir::RegisterIdx use_bump = is_start ? is_excluded : is_included;
    const ir::RegisterIdx bumped =
        emit(ir::Opcode::IntAddWrap, usize_ty, {use_value(wide), one});
    const ir::RegisterIdx bounded =
        emit(ir::Opcode::Select, usize_ty,
             {to_operand(use_bump, boolean), to_operand(bumped, usize_ty),
              use_value(wide)});
    // The bound is an index into the run, and `len` itself names the
    // end, so it is in range exactly when it does not exceed `len`. The
    // `+1` an included end or an excluded start carries is already in
    // `bounded`, so one comparison serves both spellings. Reading the
    // bound against `len + 1` instead rejected the last element an
    // inclusive end names, and read a length that wrapped.
    const ir::RegisterIdx within =
        emit(ir::Opcode::Le, boolean, {to_operand(bounded, usize_ty), len});
    const ir::RegisterIdx ok =
        emit(ir::Opcode::Or, boolean,
             {to_operand(is_unbounded, boolean), to_operand(within, boolean)});
    require(ok);
    if (failed) {
      return Val{size_one, error_type(), false, false};
    }
    const ir::OperandIdx empty_side = is_start ? const_usize(0) : len;
    const ir::RegisterIdx value =
        emit(ir::Opcode::Select, usize_ty,
             {to_operand(is_unbounded, boolean), empty_side,
              to_operand(bounded, usize_ty)});
    if (failed) {
      return Val{size_one, error_type(), false, false};
    }
    return Val{to_operand(value, usize_ty), usize_ty, false, false};
  };

  const Val start = decode(start_slot, true);
  const Val end = decode(end_slot, false);
  if (failed) {
    return false;
  }
  // An included end names an element, so its run inverts one earlier:
  // `3..=2` decodes as `3..<3`, and only the tag tells the two apart.
  // The run is ordered when the start is not past the end, and not equal
  // to it either when the end names an element. Both bounds are bounded
  // by `len` above, so the width below cannot wrap.
  const Val end_tag = load_disc(end_slot);
  const ir::RegisterIdx end_included = emit(
      ir::Opcode::Eq, boolean, {use_value(end_tag), disc_operand(included_v)});
  const ir::RegisterIdx past =
      emit(ir::Opcode::Gt, boolean, {use_value(start), use_value(end)});
  const ir::RegisterIdx equal =
      emit(ir::Opcode::Eq, boolean, {use_value(start), use_value(end)});
  const ir::RegisterIdx both =
      emit(ir::Opcode::And, boolean,
           {to_operand(end_included, boolean), to_operand(equal, boolean)});
  const ir::RegisterIdx inverted =
      emit(ir::Opcode::Or, boolean,
           {to_operand(past, boolean), to_operand(both, boolean)});
  const ir::RegisterIdx ordered = emit(
      ir::Opcode::Select, boolean,
      {to_operand(inverted, boolean), bool_operand(false), bool_operand(true)});
  require(ordered);
  if (failed) {
    return false;
  }
  const ir::RegisterIdx width =
      emit(ir::Opcode::IntSub, usize_ty, {use_value(end), use_value(start)});
  if (failed) {
    return false;
  }
  out.start = use_value(start);
  out.width = to_operand(width, usize_ty);
  return true;
}

bool Lowerer::store_bound(ast::ExprIdx expr,
                          Val range_slot,
                          std::string_view field,
                          ast::ExprIdx endpoint,
                          bool included) {
  const ast::ExprNode& node = ast.exprs[expr];
  Val slot = field_addr(range_slot, field, node.span);
  if (failed) {
    return false;
  }
  const ir::TypeIdx bound_ty = canonical_type(slot.type);
  const std::string_view variant_name =
      endpoint.is_valid() ? (included ? "Included" : "Excluded") : "Unbounded";
  u32 variant = 0;
  if (!variant_index(bound_ty, variant_name, variant)) {
    internal(node.span, "bound without declaration");
    return false;
  }
  emit_void(ir::Opcode::EnumTagSet, {slot.op, disc_operand(variant)});
  if (!endpoint.is_valid()) {
    return !failed;
  }
  const std::vector<ir::TypeIdx> payloads = variant_payload(bound_ty, variant);
  if (payloads.size() != 1) {
    internal(node.span, "bound arity");
    return false;
  }
  Val value = lower_expr(endpoint, &payloads[0]);
  if (failed || terminated_cur()) {
    return false;
  }
  const ir::RegisterIdx payload_addr =
      enum_field_addr(slot, bound_ty, variant, 0);
  emit_void(ir::Opcode::Store,
            {use_value(value), to_operand(payload_addr, payloads[0])});
  return !failed;
}

Val Lowerer::lower_range(ast::ExprIdx expr) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprRange& range = node.payload.get<ast::ExprRange>();
  const ir::TypeIdx range_ty = expr_type(expr);
  if (!is_range_type(range_ty)) {
    internal(node.span, "range without type");
    return Val{size_one, error_type(), false, false};
  }
  const ir::RegisterIdx addr = emit(ir::Opcode::Alloca, range_ty, {size_one});
  Val slot{to_operand(addr, range_ty), range_ty, true, false};
  if (!store_bound(expr, slot, "start", range.start, true)) {
    return stopped_value();
  }
  if (!store_bound(expr, slot, "end", range.end, range.inclusive)) {
    return stopped_value();
  }
  return slot;
}

Val Lowerer::lower_subslice(Val base,
                            Val range,
                            bool exclusive,
                            diag::Span span) {
  const ir::TypeTag tag = tag_of(base.type);
  if (tag == ir::TypeTag::Array) {
    if (!base.address) {
      base = address_of(base);
      if (failed) {
        return Val{size_one, error_type(), false, false};
      }
    }
    const ir::ArrayType& shape =
        builder.state()
            .array_types[builder.state().types[base.type].as_array()];
    RunBounds bounds;
    if (!run_bounds(range, const_usize(shape.count), bounds, span)) {
      return Val{size_one, error_type(), false, false};
    }
    // The address comes first and the loan second, exactly as for an
    // element borrow: the offset names a place inside the array, so
    // the borrow covers the whole array while the run is live.
    const ir::RegisterIdx element =
        emit(ir::Opcode::GetElementPtr, shape.element,
             {base.op, zero_i32, bounds.start}, {.inbounds = true});
    if (failed) {
      return Val{size_one, error_type(), false, false};
    }
    const ir::TypeIdx elem_ref =
        builder.reference_type(shape.element, exclusive);
    const ir::RegisterIdx loan = emit(ir::Opcode::Borrow, elem_ref,
                                      {to_operand(element, shape.element)});
    if (failed) {
      return Val{size_one, error_type(), false, false};
    }
    const ir::TypeIdx view =
        builder.reference_type(builder.slice_type(shape.element), exclusive);
    return build_slice_value(to_operand(loan, elem_ref), bounds.width, view,
                             span);
  }
  if (is_slice_ref(base.type)) {
    const bool element_exclusive = tag_of(base.type) == ir::TypeTag::MutRef;
    const Val material = materialize(base);
    if (failed) {
      return Val{size_one, error_type(), false, false};
    }
    ir::OperandIdx bytes = ir::OperandIdx::invalid();
    ir::OperandIdx len = ir::OperandIdx::invalid();
    if (!slice_parts(material, bytes, len)) {
      return Val{size_one, error_type(), false, false};
    }
    const ir::SliceType& shape =
        builder.state().slice_types
            [builder.state().types[slice_pointee(base.type)].as_slice()];
    RunBounds bounds;
    if (!run_bounds(range, len, bounds, span)) {
      return Val{size_one, error_type(), false, false};
    }
    const ir::TypeIdx elem_ref =
        builder.reference_type(shape.element, element_exclusive);
    const ir::RegisterIdx element =
        emit(ir::Opcode::ElemOffset, elem_ref, {bytes, bounds.start});
    if (failed) {
      return Val{size_one, error_type(), false, false};
    }
    return build_slice_value(to_operand(element, elem_ref), bounds.width,
                             base.type, span);
  }
  if (tag == ir::TypeTag::Str) {
    const Val material = materialize(base);
    if (failed) {
      return Val{size_one, error_type(), false, false};
    }
    ir::OperandIdx bytes = ir::OperandIdx::invalid();
    ir::OperandIdx len = ir::OperandIdx::invalid();
    if (!str_parts(material, bytes, len)) {
      return Val{size_one, error_type(), false, false};
    }
    RunBounds bounds;
    if (!run_bounds(range, len, bounds, span)) {
      return Val{size_one, error_type(), false, false};
    }
    const ir::TypeIdx byte_ref =
        builder.reference_type(builder.primitive(ir::TypeTag::U8), false);
    const ir::RegisterIdx byte =
        emit(ir::Opcode::ElemOffset, byte_ref, {bytes, bounds.start});
    if (failed) {
      return Val{size_one, error_type(), false, false};
    }
    return build_slice_value(to_operand(byte, byte_ref), bounds.width,
                             builder.primitive(ir::TypeTag::Str), span);
  }
  internal(span, "run of a non-container");
  return Val{size_one, error_type(), false, false};
}

Val Lowerer::lower_str_intrinsic(ast::ExprIdx expr, std::string_view name) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprCall& call = node.payload.get<ast::ExprCall>();
  if (call.args.empty()) {
    internal(node.span, "intrinsic arity");
    return Val{size_one, error_type(), false, false};
  }
  const ir::TypeIdx str_ty = builder.primitive(ir::TypeTag::Str);
  const ir::TypeIdx usize_ty = usize_type();
  const ir::TypeIdx u8_ty = builder.primitive(ir::TypeTag::U8);
  const ir::TypeIdx boolean = builder.primitive(ir::TypeTag::I1);
  Val receiver = lower_expr(call.args[0], &str_ty);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  const Val material = materialize(receiver);
  ir::OperandIdx bytes = ir::OperandIdx::invalid();
  ir::OperandIdx len = ir::OperandIdx::invalid();
  if (!str_parts(material, bytes, len)) {
    return Val{size_one, error_type(), false, false};
  }
  if (name == "str_len") {
    return Val{len, usize_ty, false, false};
  }
  auto lower_index = [&](ast::ExprIdx arg, ir::OperandIdx& out) {
    Val value = lower_expr(arg, &usize_ty);
    if (failed) {
      return false;
    }
    out = use_value(value);
    return true;
  };
  if (name == "str_byte") {
    if (call.args.size() != 2) {
      internal(node.span, "intrinsic arity");
      return Val{size_one, error_type(), false, false};
    }
    ir::OperandIdx index = ir::OperandIdx::invalid();
    if (!lower_index(call.args[1], index)) {
      return Val{size_one, error_type(), false, false};
    }
    const ir::RegisterIdx in_bounds =
        emit(ir::Opcode::Lt, boolean, {index, len});
    const ir::BlockIdx ok_block = reserve_block();
    const ir::BlockIdx bad_block = reserve_block();
    emit_cond_br(to_operand(in_bounds, boolean), ok_block, bad_block);
    switch_to(bad_block);
    emit_panic(node.span, str_operand("index out of bounds"));
    switch_to(ok_block);
    if (failed) {
      return Val{size_one, error_type(), false, false};
    }
    const ir::OperandIdx addr = advance_ptr(bytes, index, node.span);
    if (failed) {
      return Val{size_one, error_type(), false, false};
    }
    const ir::RegisterIdx loaded = emit(ir::Opcode::Load, u8_ty, {addr});
    return Val{to_operand(loaded, u8_ty), u8_ty, false, false};
  }
  if (name == "str_slice") {
    if (call.args.size() != 3) {
      internal(node.span, "intrinsic arity");
      return Val{size_one, error_type(), false, false};
    }
    ir::OperandIdx start = ir::OperandIdx::invalid();
    if (!lower_index(call.args[1], start)) {
      return Val{size_one, error_type(), false, false};
    }
    ir::OperandIdx end = ir::OperandIdx::invalid();
    if (!lower_index(call.args[2], end)) {
      return Val{size_one, error_type(), false, false};
    }
    const ir::RegisterIdx ordered = emit(ir::Opcode::Gt, boolean, {start, end});
    const ir::RegisterIdx bounded = emit(ir::Opcode::Gt, boolean, {end, len});
    const ir::RegisterIdx bad =
        emit(ir::Opcode::Or, boolean,
             {to_operand(ordered, boolean), to_operand(bounded, boolean)});
    const ir::BlockIdx ok_block = reserve_block();
    const ir::BlockIdx bad_block = reserve_block();
    emit_cond_br(to_operand(bad, boolean), bad_block, ok_block);
    switch_to(bad_block);
    emit_panic(node.span, str_operand("slice out of bounds"));
    switch_to(ok_block);
    if (failed) {
      return Val{size_one, error_type(), false, false};
    }
    // A scalar boundary is the start of a code point. Reading the byte
    // there tells us a continuation cannot open one; the end of the
    // view is a boundary by definition. An empty view has no byte to
    // read, so it skips the check altogether.
    const ir::TypeIdx byte_ref = builder.reference_type(u8_ty, false);
    const ir::OperandIdx mask_c0 = imm_from_u64(ir::TypeTag::U8, u8_ty, 0xC0);
    const ir::OperandIdx mask_80 = imm_from_u64(ir::TypeTag::U8, u8_ty, 0x80);
    const auto continuation = [&](ir::OperandIdx pos) {
      const ir::RegisterIdx at_end = emit(ir::Opcode::Eq, boolean, {pos, len});
      const ir::RegisterIdx last =
          emit(ir::Opcode::IntSub, usize_ty, {len, const_usize(1)});
      const ir::RegisterIdx read_at =
          emit(ir::Opcode::Select, usize_ty,
               {to_operand(at_end, boolean), to_operand(last, usize_ty), pos});
      const ir::RegisterIdx addr = emit(ir::Opcode::ElemOffset, byte_ref,
                                        {bytes, to_operand(read_at, usize_ty)});
      const ir::RegisterIdx byte =
          emit(ir::Opcode::Load, u8_ty, {to_operand(addr, byte_ref)});
      const ir::RegisterIdx high =
          emit(ir::Opcode::And, u8_ty, {to_operand(byte, u8_ty), mask_c0});
      const ir::RegisterIdx is_cont =
          emit(ir::Opcode::Eq, boolean, {to_operand(high, u8_ty), mask_80});
      return emit(ir::Opcode::And, boolean,
                  {to_operand(emit(ir::Opcode::Not, boolean,
                                   {to_operand(at_end, boolean)}),
                              boolean),
                   to_operand(is_cont, boolean)});
    };
    const ir::BlockIdx check_block = reserve_block();
    const ir::BlockIdx join_block = reserve_block();
    const ir::RegisterIdx len_is_zero =
        emit(ir::Opcode::Eq, boolean,
             {len, imm_from_u64(ir::TypeTag::Usize, usize_ty, 0)});
    emit_cond_br(to_operand(len_is_zero, boolean), join_block, check_block);
    switch_to(check_block);
    const ir::RegisterIdx start_bad = continuation(start);
    const ir::RegisterIdx end_bad = continuation(end);
    const ir::RegisterIdx boundary_bad =
        emit(ir::Opcode::Or, boolean,
             {to_operand(start_bad, boolean), to_operand(end_bad, boolean)});
    const ir::BlockIdx boundary_ok = reserve_block();
    const ir::BlockIdx boundary_fail = reserve_block();
    emit_cond_br(to_operand(boundary_bad, boolean), boundary_fail, boundary_ok);
    switch_to(boundary_fail);
    emit_panic(node.span, str_operand("slice not on a scalar boundary"));
    switch_to(boundary_ok);
    emit_br(join_block);
    switch_to(join_block);
    if (failed) {
      return Val{size_one, error_type(), false, false};
    }
    // A byte reference at `start`: the element offset names a place
    // inside the source buffer, so the loan the view carries reaches
    // the result str the way it reaches the one `str_from_parts`
    // builds. Advancing by integer arithmetic would leave the register
    // loan-free, and a slice would then outlive the growth that frees
    // the buffer under it.
    const ir::RegisterIdx sub_ref =
        emit(ir::Opcode::ElemOffset, byte_ref, {bytes, start});
    if (failed) {
      return Val{size_one, error_type(), false, false};
    }
    const ir::RegisterIdx width =
        emit(ir::Opcode::IntSub, usize_ty, {end, start});
    const ir::RegisterIdx addr = emit(ir::Opcode::Alloca, str_ty, {size_one});
    const ir::RegisterIdx field0 =
        emit(ir::Opcode::GetElementPtr, builder.primitive(ir::TypeTag::Ptr),
             {to_operand(addr, str_ty), zero_i32, index_operand(0)});
    emit_void(ir::Opcode::Store,
              {to_operand(sub_ref, builder.primitive(ir::TypeTag::Ptr)),
               to_operand(field0, builder.primitive(ir::TypeTag::Ptr))});
    const ir::RegisterIdx field1 =
        emit(ir::Opcode::GetElementPtr, usize_ty,
             {to_operand(addr, str_ty), zero_i32, index_operand(1)});
    emit_void(ir::Opcode::Store,
              {to_operand(width, usize_ty), to_operand(field1, usize_ty)});
    const ir::RegisterIdx loaded =
        emit(ir::Opcode::Load, str_ty, {to_operand(addr, str_ty)});
    return Val{to_operand(loaded, str_ty), str_ty, false, false};
  }
  internal(node.span, "unknown intrinsic");
  return Val{size_one, error_type(), false, false};
}

Val Lowerer::lower_panic(ast::ExprIdx expr) {
  const ast::ExprNode& call = ast.exprs[expr];
  if (call.payload.get<ast::ExprCall>().args.size() != 1) {
    internal(call.span, "intrinsic arity");
    return Val{size_one, error_type(), false, false};
  }
  const ir::TypeIdx str = builder.primitive(ir::TypeTag::Str);
  Val arg = lower_expr(call.payload.get<ast::ExprCall>().args[0], &str);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  const Val material = materialize(arg);
  // Fat strings cross the ABI as (bytes, len).
  const ir::TypeIdx ptr_ty = builder.primitive(ir::TypeTag::Ptr);
  const ir::TypeIdx usize_ty = usize_type();
  const ir::RegisterIdx bytes =
      emit(ir::Opcode::ExtractValue, ptr_ty, {material.op, index_operand(0)});
  const ir::RegisterIdx len =
      emit(ir::Opcode::ExtractValue, usize_ty, {material.op, index_operand(1)});

  // `panic` is the one name-based fallback left: it aborts through the
  // runtime. `print` and `println` are io's declarations, expanded by
  // package.
  emit_panic_registers(call.span, bytes, len);
  return Val{size_one, builder.never_type(), false, false};
}

Val Lowerer::lower_debug_assert_intrinsic(
    ast::ExprIdx expr,
    const analyzer::CheckedModule::FnSig& sig) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprCall& call = node.payload.get<ast::ExprCall>();
  if (call.args.size() != 2) {
    internal(node.span, "intrinsic arity");
    return Val{size_one, error_type(), false, false};
  }
  if (!asserts) {
    // The profile gates the check off, arguments included: nothing
    // the call names is evaluated.
    return Val{size_one, builder.primitive(ir::TypeTag::Void), false, false};
  }
  Val cond = lower_expr(call.args[0], &sig.params[0]);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  const Val material = materialize(cond);
  const ir::BlockIdx ok_block = reserve_block();
  const ir::BlockIdx bad_block = reserve_block();
  emit_cond_br(material.op, ok_block, bad_block);
  switch_to(bad_block);
  Val msg = lower_expr(call.args[1], &sig.params[1]);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  const Val message = materialize(msg);
  emit_panic(node.span, message.op);
  switch_to(ok_block);
  if (failed) {
    return stopped_value();
  }
  return Val{size_one, builder.primitive(ir::TypeTag::Void), false, false};
}

Val Lowerer::lower_trap_intrinsic(ast::ExprIdx expr) {
  const ast::ExprNode& node = ast.exprs[expr];
  if (node.payload.get<ast::ExprCall>().args.size() != 0) {
    internal(node.span, "intrinsic arity");
    return Val{size_one, error_type(), false, false};
  }
  emit_void(ir::Opcode::Unreachable, {});
  return Val{size_one, builder.never_type(), false, false};
}

Val Lowerer::lower_position_intrinsic(ast::ExprIdx expr,
                                      std::string_view name) {
  const ast::ExprNode& node = ast.exprs[expr];
  if (node.payload.get<ast::ExprCall>().args.size() != 0) {
    internal(node.span, "intrinsic arity");
    return Val{size_one, error_type(), false, false};
  }
  if (name == "file") {
    std::string_view file_name;
    if (sources != nullptr) {
      if (const std::optional<std::string_view> known =
              sources->name(node.span.file)) {
        file_name = *known;
      }
    }
    const ir::TypeIdx str = builder.primitive(ir::TypeTag::Str);
    const ir::ImmutableIdx imm = builder.immutable(
        {.type = str, .data = {.str_id_value = intern(file_name)}});
    return Val{to_operand(imm, str), str, false, false};
  }
  const ir::TypeIdx usize_ty = usize_type();
  u32 value = 0;
  if (sources != nullptr) {
    if (const std::optional<std::string_view> bytes =
            sources->bytes(node.span.file)) {
      const diag::LineColumn at = diag::line_column(*bytes, node.span.offset);
      value = name == "line" ? at.line : at.column;
    }
  }
  ir::Immutable imm{.type = usize_ty, .data = {}};
  if (ir::pointer_width_tag(tag_of(usize_ty), width) == ir::TypeTag::U64) {
    imm.data.u64_value = value;
  } else {
    imm.data.u32_value = value;
  }
  return Val{to_operand(builder.immutable(imm), usize_ty), usize_ty, false,
             false};
}

// The slice behind a slice reference, or invalid when the type is
// not one. The fat struct rides by value everywhere below the type
// checker; the reference wrapper is borrowck-only.
ir::TypeIdx Lowerer::slice_pointee(ir::TypeIdx type) const {
  const ir::TypeTag tag = tag_of(type);
  if (tag != ir::TypeTag::Ref && tag != ir::TypeTag::MutRef) {
    return ir::TypeIdx(base::INVALID_IDX);
  }
  const ir::TypeIdx pointee =
      builder.ref_types()[builder.types()[type].as_ref()].pointee;
  if (tag_of(pointee) != ir::TypeTag::Slice) {
    return ir::TypeIdx(base::INVALID_IDX);
  }
  return pointee;
}

// Whether a parameter wants a fat slice pointer: a reference whose
// pointee is a slice. Array arguments decay into these at call
// boundaries, and slice values already have the shape.
bool Lowerer::is_slice_ref(ir::TypeIdx param) const {
  return slice_pointee(param).is_valid();
}

ir::OperandIdx Lowerer::arg_for(Val arg, ir::TypeIdx param) {
  // A closure value where a bare function type is expected hands over
  // the view, which borrows the environment the value owns.
  if (tag_of(param) == ir::TypeTag::Func &&
      tag_of(arg.type) != ir::TypeTag::Func) {
    return use_value(closure_view(arg));
  }
  if (!is_ref_tag(tag_of(param))) {
    return use_value(arg);
  }
  // Array-to-slice decay: `&[T; N]` where `&[T]` is expected builds the
  // fat pointer, keeping the array's length as the length. The borrow
  // on the array keeps it alive; the stores below carry that loan into
  // the view. A value already of reference-to-array shape builds from
  // itself, carrying the loans its flow already has.
  if (is_slice_ref(param)) {
    if (arg.address && tag_of(arg.type) == ir::TypeTag::Array) {
      const ir::ArrayType& shape =
          builder.state()
              .array_types[builder.state().types[arg.type].as_array()];
      const bool exclusive = tag_of(param) == ir::TypeTag::MutRef;
      const ir::TypeIdx ref = builder.reference_type(arg.type, exclusive);
      const ir::RegisterIdx loan = emit(ir::Opcode::Borrow, ref, {arg.op});
      if (failed) {
        return ir::OperandIdx(base::INVALID_IDX);
      }
      const ir::TypeIdx usize_ty = usize_type();
      ir::Immutable imm{.type = usize_ty, .data = {}};
      if (ir::pointer_width_tag(tag_of(usize_ty), width) == ir::TypeTag::U64) {
        imm.data.u64_value = shape.count;
      } else {
        imm.data.u32_value = static_cast<u32>(shape.count);
      }
      Val fat = build_slice_value(to_operand(loan, ref),
                                  to_operand(builder.immutable(imm), usize_ty),
                                  param, cur_span_);
      if (failed) {
        return ir::OperandIdx(base::INVALID_IDX);
      }
      return fat.op;
    }
    Val refv = arg;
    if (refv.address) {
      refv = materialize(refv);
      if (failed) {
        return ir::OperandIdx(base::INVALID_IDX);
      }
    }
    if (tag_of(refv.type) == ir::TypeTag::Ref ||
        tag_of(refv.type) == ir::TypeTag::MutRef) {
      const ir::TypeIdx pointee =
          builder.ref_types()[builder.types()[refv.type].as_ref()].pointee;
      if (tag_of(pointee) == ir::TypeTag::Array) {
        const ir::ArrayType& shape =
            builder.state()
                .array_types[builder.state().types[pointee].as_array()];
        const ir::TypeIdx usize_ty = usize_type();
        ir::Immutable imm{.type = usize_ty, .data = {}};
        if (ir::pointer_width_tag(tag_of(usize_ty), width) ==
            ir::TypeTag::U64) {
          imm.data.u64_value = shape.count;
        } else {
          imm.data.u32_value = static_cast<u32>(shape.count);
        }
        Val fat = build_slice_value(
            refv.op, to_operand(builder.immutable(imm), usize_ty), param,
            cur_span_);
        if (failed) {
          return ir::OperandIdx(base::INVALID_IDX);
        }
        return fat.op;
      }
    }
  }
  // A reborrow is implicit at an argument and at a receiver, so the
  // place is loaned here whether or not the source wrote a `&`. Without
  // the instruction the borrow checker has nothing to record, and a
  // `&Self -> &T` accessor hands back a pointer no loan covers.
  const auto loan_place = [&](const Val& place, bool exclusive) {
    const ir::TypeIdx ref = builder.reference_type(place.type, exclusive);
    const ir::RegisterIdx loan = emit(ir::Opcode::Borrow, ref, {place.op});
    return Val{to_operand(loan, ref), ref, false, false};
  };
  if (arg.address) {
    if (is_ref_tag(tag_of(arg.type))) {
      return materialize(arg).op;
    }
    return loan_place(arg, tag_of(param) == ir::TypeTag::MutRef).op;
  }
  if (is_ref_tag(tag_of(arg.type))) {
    return arg.op;
  }
  return loan_place(address_of(arg), tag_of(param) == ir::TypeTag::MutRef).op;
}

Val Lowerer::load_disc(Val place) {
  const ir::TypeIdx i32 = builder.primitive(ir::TypeTag::I32);
  const ir::RegisterIdx disc = emit(ir::Opcode::EnumTagLoad, i32, {place.op});
  return Val{to_operand(disc, i32), i32, false, false};
}

// Unit payloads (`()` fields) carry no data; construction stores
// nothing and bindings receive a Void value.
bool Lowerer::is_unit_payload(const std::vector<ir::TypeIdx>& payloads) {
  if (payloads.empty()) {
    return false;
  }
  for (ir::TypeIdx field : payloads) {
    if (tag_of(field) != ir::TypeTag::Void) {
      return false;
    }
  }
  return true;
}

Val Lowerer::void_value() {
  return Val{size_one, builder.primitive(ir::TypeTag::Void), false, false};
}

// Value of payload field `field` of variant `variant` at the enum
// place; the field address is the backend's, and a bool's byte is read
// as the byte it occupies.
Val Lowerer::load_payload_field(Val place,
                                ir::TypeIdx enum_type,
                                u32 variant,
                                u32 field) {
  const std::vector<ir::TypeIdx> payloads = variant_payload(enum_type, variant);
  DCHECK(field < payloads.size());
  const ir::TypeIdx field_type = payloads[field];
  const ir::RegisterIdx at = enum_field_addr(place, enum_type, variant, field);
  const ir::RegisterIdx loaded =
      emit(ir::Opcode::Load, field_type, {to_operand(at, field_type)});
  return Val{to_operand(loaded, field_type), field_type, false, false};
}

void Lowerer::emit_br(ir::BlockIdx target) {
  emit_void(ir::Opcode::Br,
            {builder.operand(ir::Operand::from_block(
                target, builder.primitive(ir::TypeTag::Void)))});
}

void Lowerer::emit_cond_br(ir::OperandIdx cond,
                           ir::BlockIdx then_block,
                           ir::BlockIdx else_block) {
  const ir::TypeIdx void_ty = builder.primitive(ir::TypeTag::Void);
  emit_void(
      ir::Opcode::CondBr,
      {cond, builder.operand(ir::Operand::from_block(then_block, void_ty)),
       builder.operand(ir::Operand::from_block(else_block, void_ty))});
}

ir::OperandIdx Lowerer::bool_operand(bool value) {
  const ir::TypeIdx i1 = builder.primitive(ir::TypeTag::I1);
  ir::Immutable imm{.type = i1, .data = {}};
  imm.data.i1_value = value;
  return to_operand(builder.immutable(imm), i1);
}

void Lowerer::emit_panic(diag::Span span, ir::OperandIdx message) {
  const ir::TypeIdx ptr_ty = builder.primitive(ir::TypeTag::Ptr);
  const ir::TypeIdx usize_ty = usize_type();
  const ir::RegisterIdx bytes =
      emit(ir::Opcode::ExtractValue, ptr_ty, {message, index_operand(0)});
  const ir::RegisterIdx len =
      emit(ir::Opcode::ExtractValue, usize_ty, {message, index_operand(1)});
  emit_panic_registers(span, bytes, len);
}

void Lowerer::emit_panic_registers(diag::Span span,
                                   ir::RegisterIdx bytes,
                                   ir::RegisterIdx len) {
  const ir::TypeIdx ptr_ty = builder.primitive(ir::TypeTag::Ptr);
  const ir::TypeIdx usize_ty = usize_type();
  const ir::OperandIdx where = where_operand(span);
  const ir::RegisterIdx where_bytes =
      emit(ir::Opcode::ExtractValue, ptr_ty, {where, index_operand(0)});
  const ir::RegisterIdx where_len =
      emit(ir::Opcode::ExtractValue, usize_ty, {where, index_operand(1)});
  const ir::ExternalFunctionIdx ext =
      declare_external(symbol::runtime_symbol("panic"), builder.never_type(),
                       {ptr_ty, usize_ty, ptr_ty, usize_ty});
  emit_void(ir::Opcode::Call,
            {builder.operand(ir::Operand::from_external_function(
                 ext, builder.primitive(ir::TypeTag::Function))),
             to_operand(bytes, ptr_ty), to_operand(len, usize_ty),
             to_operand(where_bytes, ptr_ty), to_operand(where_len, usize_ty)});
  emit_void(ir::Opcode::Unreachable, {});
}

ir::OperandIdx Lowerer::where_operand(diag::Span span) {
  if (sources == nullptr || span.file == source::UNKNOWN_FILE) {
    return str_operand("");
  }
  const std::optional<std::string_view> name = sources->name(span.file);
  const std::optional<std::string_view> bytes = sources->bytes(span.file);
  if (!name.has_value() || !bytes.has_value()) {
    return str_operand("");
  }
  const diag::LineColumn at = where_scan_.locate(*bytes, span.offset);
  const ir::TypeIdx str = builder.primitive(ir::TypeTag::Str);
  const str::StringPoolId id =
      intern_copied(fmt::format("{}:{}:{}", *name, at.line, at.column));
  const ir::ImmutableIdx imm =
      builder.immutable({.type = str, .data = {.str_id_value = id}});
  return to_operand(imm, str);
}

ir::OperandIdx Lowerer::str_operand(std::string_view message) {
  const ir::TypeIdx str = builder.primitive(ir::TypeTag::Str);
  const ir::ImmutableIdx imm = builder.immutable(
      {.type = str, .data = {.str_id_value = intern(message)}});
  return to_operand(imm, str);
}

Val Lowerer::lower_method_call(ast::ExprIdx expr) {
  const ast::ExprNode& method = ast.exprs[expr];
  const ast::ExprMethodCall& call = method.payload.get<ast::ExprMethodCall>();
  // `args.len()` on a variadic specialization is a compile-time count
  // of the collected runtime slots, not a method call.
  if (call.name.name == "len" && call.args.empty() &&
      !variadic_slots_.empty()) {
    const ir::TypeIdx recv = expr_type(call.receiver);
    if (tag_of(recv) == ir::TypeTag::Tuple) {
      const ir::TupleType& shape =
          builder.tuple_types()[builder.types()[recv].as_tuple()];
      if (shape.elements.empty()) {
        const ir::TypeIdx usize = builder.primitive(ir::TypeTag::Usize);
        return Val{
            imm_from_u64(ir::TypeTag::Usize, usize, variadic_slots_.size()),
            usize, false, false};
      }
    }
  }
  const analyzer::CheckedModule::CallTarget* target = call_target(expr);
  if (target == nullptr || !target->is_method) {
    internal(method.span, "method call without target");
    return Val{size_one, error_type(), false, false};
  }
  const analyzer::CheckedModule& def = pkg.modules[target->module];
  const analyzer::CheckedModule::MethodInfo& info = def.methods[target->index];
  // A reference receiver borrows the place it names; anything else
  // evaluates to a value first.
  const ast::ExprIdx receiver_expr =
      method.payload.get<ast::ExprMethodCall>().receiver;
  // A reference receiver borrows the place it names, including a
  // temporary: `place_addr` gives one a slot in this frame, which the
  // drop walk ends at the enclosing block.
  // A range index names a view, not a place: `s[run]` already reaches
  // the run through a reference, so a reference receiver takes that
  // value instead of the address of an element. Reading it as a place
  // built an element access out of a Range value.
  const bool receiver_is_run =
      ast.exprs[receiver_expr].kind == ast::ExprKind::Index &&
      is_range_type(expr_type(
          ast.exprs[receiver_expr].payload.get<ast::ExprIndex>().index));
  const bool receiver_borrows =
      is_ref_tag(tag_of(info.params[0])) && !receiver_is_run;
  if (receiver_borrows) {
    record_borrow_of(receiver_expr);
  }
  Val receiver = receiver_borrows ? place_addr(receiver_expr)
                                  : lower_expr(receiver_expr, nullptr);
  // A by-value receiver that names a field moves it out of its owner,
  // so the owner's drop skips it; a local already carries the marker.
  if (!is_ref_tag(tag_of(info.params[0]))) {
    mark_field_move(receiver_expr);
  }
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  const std::span<const ast::ExprIdx> method_args =
      method.payload.get<ast::ExprMethodCall>().args;
  if (!info.item.is_valid()) {
    // A call on a type parameter: the parametric form knows the bound's
    // spec and the method, and the specialization resolves the
    // implementation. A variadic slot carries only a marker at check
    // time; its receiver's lowered type names the concrete dispatch.
    const usize expected = info.params.empty() ? 0 : info.params.size() - 1;
    if (method_args.size() != expected) {
      internal(method.span, "call arity");
      return Val{size_one, error_type(), false, false};
    }
    ir::TypeIdx dispatch_self = info.self_type;
    std::vector<ir::TypeIdx> dispatch_params = info.params;
    bool slot_receiver = false;
    if (tag_of(info.self_type) == ir::TypeTag::Tuple) {
      const ir::TupleType& shape =
          builder.tuple_types()[builder.types()[info.self_type].as_tuple()];
      slot_receiver = shape.elements.size() == 1 &&
                      tag_of(shape.elements[0]) == ir::TypeTag::Error;
    }
    if (slot_receiver) {
      dispatch_self = receiver.type;
      if (!dispatch_params.empty()) {
        const ir::TypeTag param_tag = tag_of(dispatch_params[0]);
        if (param_tag == ir::TypeTag::Ref || param_tag == ir::TypeTag::MutRef) {
          dispatch_params[0] = builder.reference_type(
              dispatch_self, param_tag == ir::TypeTag::MutRef);
        } else {
          dispatch_params[0] = dispatch_self;
        }
      }
    }
    const str::StringPoolId spec_name =
        info.spec < pkg.specs.size() ? intern_name(pkg.specs[info.spec].name)
                                     : str::INVALID_STRING_POOL_ID;
    const ir::ParametricCalleeIdx callee = parametric_callee_record(
        ir::ParametricCalleeKind::Dispatch, ir::FunctionIdx::invalid(),
        spec_name, intern_name(info.name), {dispatch_self});
    if (failed) {
      return stopped_value();
    }
    std::vector<ir::OperandIdx> ops;
    ops.push_back(arg_for(receiver, info.params[0]));
    const std::optional<ast::ExprIdx> receiver_place =
        can_write_through(tag_of(info.params[0])) &&
                is_rooted_place(receiver_expr)
            ? std::optional<ast::ExprIdx>(receiver_expr)
            : std::nullopt;
    // A dispatch names no implementation yet, so the keep summary is
    // asked of the spec declaration, which answers for its
    // implementations.
    const ast::ItemIdx dispatch_item =
        info.item.is_valid()
            ? info.item
            : (info.spec < pkg.specs.size() ? pkg.specs[info.spec].item
                                            : ast::ItemIdx::invalid());
    if (!lower_call_arguments(
            method_args, std::span<const ir::TypeIdx>(info.params).subspan(1),
            {}, receiver_place, ops, dispatch_item, 1)) {
      return stopped_value();
    }
    return emit_parametric_call(ops, dispatch_params, info.ret, callee,
                                method.span);
  }
  if (info.method_inst == analyzer::PARAM_INST ||
      signature_mentions_param(info.params, info.ret, info.self_type) ||
      (info.item.is_valid() &&
       parametric_fn_by_item_.contains(info.item.idx))) {
    // The method is a generic item: the call records it with the
    // arguments the receiver's instantiation resolved.
    const usize expected = info.params.empty() ? 0 : info.params.size() - 1;
    if (method_args.size() != expected) {
      internal(method.span, "call arity");
      return Val{size_one, error_type(), false, false};
    }
    std::vector<ir::TypeIdx> type_args = receiver_type_args(info.self_type);
    for (const ir::TypeIdx arg : info.method_args) {
      type_args.push_back(arg);
    }
    const ir::ParametricCalleeIdx callee =
        generic_callee(info.item, type_args, method.span);
    if (failed) {
      return stopped_value();
    }
    std::vector<ir::OperandIdx> ops;
    ops.push_back(arg_for(receiver, info.params[0]));
    const std::optional<ast::ExprIdx> receiver_place =
        can_write_through(tag_of(info.params[0])) &&
                is_rooted_place(receiver_expr)
            ? std::optional<ast::ExprIdx>(receiver_expr)
            : std::nullopt;
    if (!lower_call_arguments(
            method_args, std::span<const ir::TypeIdx>(info.params).subspan(1),
            {}, receiver_place, ops, info.item, 1)) {
      return stopped_value();
    }
    return emit_parametric_call(ops, info.params, info.ret, callee,
                                method.span);
  }
  const std::optional<u32> summary = summary_module_of(info.item);
  if (summary.has_value()) {
    std::vector<ir::TypeIdx> type_args = receiver_type_args(info.self_type);
    for (const ir::TypeIdx arg : info.method_args) {
      type_args.push_back(arg);
    }
    return lower_summary_call(expr, info.name, info.params, info.ret, info.item,
                              *summary, method_args, receiver, type_args);
  }
  const std::vector<u32> comp = comp_positions(info.item);
  if (!comp.empty() && comp[0] == 0) {
    unsupported(method.span, "comp method receiver");
    return Val{size_one, error_type(), false, false};
  }
  std::vector<CompVal> comp_args;
  for (u32 pos : comp) {
    CompVal arg;
    if (!comp_lowering_.evaluate(module, method_args[pos - 1], arg)) {
      return Val{size_one, error_type(), false, false};
    }
    comp_args.push_back(std::move(arg));
  }
  ir::FunctionIdx fn =
      fn_index(target->module, info.item, info.name, info.params, info.ret,
               callee_inst(target), std::move(comp_args),
               ir::SymbolKind::Method, info.method_args, info.self_type);
  if (!fn.is_valid()) {
    return Val{size_one, error_type(), false, false};
  }
  std::vector<ir::OperandIdx> ops;
  ops.push_back(builder.operand(ir::Operand::from_function(
      fn, builder.primitive(ir::TypeTag::Function))));
  ops.push_back(arg_for(receiver, info.params[0]));
  // The places this call lends to the callee. A value the callee keeps
  // can land in any of them, so it has to outlive them.
  std::vector<u32> arg_comp;
  arg_comp.reserve(comp.size());
  for (const u32 pos : comp) {
    arg_comp.push_back(pos - 1);
  }
  const std::optional<ast::ExprIdx> receiver_place =
      can_write_through(tag_of(info.params[0])) &&
              is_rooted_place(receiver_expr)
          ? std::optional<ast::ExprIdx>(receiver_expr)
          : std::nullopt;
  // A type parameter accepts the value into storage the callee owns, so
  // its signature does not say whether the value is kept: `Vec::push`
  // writes its element into the buffer. The instance's type
  // arguments are the parameters the callee called its own.
  if (!lower_call_arguments(
          method_args, std::span<const ir::TypeIdx>(info.params).subspan(1),
          arg_comp, receiver_place, ops, info.item, 1)) {
    return stopped_value();
  }
  if (tag_of(info.ret) == ir::TypeTag::Void) {
    emit_void(ir::Opcode::Call, ops);
    return Val{size_one, info.ret, false, false};
  }
  const ir::RegisterIdx dst = emit(ir::Opcode::Call, info.ret, ops);
  return Val{to_operand(dst, info.ret), info.ret, false, false};
}

Val Lowerer::lower_spec_index(ast::ExprIdx expr,
                              const analyzer::CheckedModule::CallTarget* target,
                              bool as_place) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprIndex& index = node.payload.get<ast::ExprIndex>();
  const analyzer::CheckedModule& def = pkg.modules[target->module];
  const analyzer::CheckedModule::MethodInfo& info = def.methods[target->index];
  // The canonical declaration has no comp parameter, so the call is an
  // ordinary one.
  if (!comp_positions(info.item).empty()) {
    internal(node.span, "comp index method");
    return Val{size_one, error_type(), as_place, false};
  }
  // A reference receiver borrows the place it names; anything else
  // evaluates to a value first, exactly like a method call.
  Val receiver =
      is_ref_tag(tag_of(info.params[0])) && is_rooted_place(index.receiver)
          ? place_addr(index.receiver)
          : lower_expr(index.receiver, nullptr);
  if (failed) {
    return Val{size_one, error_type(), as_place, false};
  }
  if (!info.item.is_valid() ||
      signature_mentions_param(info.params, info.ret, info.self_type) ||
      (info.item.is_valid() &&
       parametric_fn_by_item_.contains(info.item.idx))) {
    // Indexing a type parameter or a generic item: the parametric form
    // records the call, and the specialization resolves it to the
    // concrete method.
    Val arg = lower_expr(index.index, &info.params[1]);
    if (failed) {
      return Val{size_one, error_type(), as_place, false};
    }
    ir::ParametricCalleeIdx callee = ir::ParametricCalleeIdx::invalid();
    if (!info.item.is_valid()) {
      const str::StringPoolId spec_name =
          info.spec < pkg.specs.size() ? intern_name(pkg.specs[info.spec].name)
                                       : str::INVALID_STRING_POOL_ID;
      callee = parametric_callee_record(
          ir::ParametricCalleeKind::Dispatch, ir::FunctionIdx::invalid(),
          spec_name, intern_name(info.name), {info.self_type});
    } else {
      std::vector<ir::TypeIdx> type_args = receiver_type_args(info.self_type);
      for (const ir::TypeIdx type_arg : info.method_args) {
        type_args.push_back(type_arg);
      }
      callee = generic_callee(info.item, type_args, node.span);
    }
    if (failed) {
      return Val{size_one, error_type(), as_place, false};
    }
    std::vector<ir::OperandIdx> ops;
    ops.push_back(arg_for(receiver, info.params[0]));
    ops.push_back(arg_for(arg, info.params[1]));
    const Val call =
        emit_parametric_call(ops, info.params, info.ret, callee, node.span);
    if (failed) {
      return Val{size_one, error_type(), as_place, false};
    }
    const ir::TypeIdx element =
        builder.ref_types()[builder.types()[info.ret.idx].as_ref()].pointee;
    const Val place{call.op, element, true, true, true};
    return as_place ? place : materialize(place);
  }
  const ir::FunctionIdx fn = fn_index(
      target->module, info.item, info.name, info.params, info.ret,
      callee_inst(target), std::vector<CompVal>{}, ir::SymbolKind::Method,
      /*extra_generics=*/{}, info.self_type);
  if (!fn.is_valid()) {
    return Val{size_one, error_type(), as_place, false};
  }
  Val arg = lower_expr(index.index, &info.params[1]);
  if (failed) {
    return Val{size_one, error_type(), as_place, false};
  }
  std::vector<ir::OperandIdx> ops;
  ops.push_back(builder.operand(ir::Operand::from_function(
      fn, builder.primitive(ir::TypeTag::Function))));
  ops.push_back(arg_for(receiver, info.params[0]));
  ops.push_back(arg_for(arg, info.params[1]));
  const ir::RegisterIdx dst = emit(ir::Opcode::Call, info.ret, ops);
  const ir::TypeTag ret_tag = tag_of(info.ret);
  if (ret_tag != ir::TypeTag::Ref && ret_tag != ir::TypeTag::MutRef) {
    internal(node.span, "index method without a reference result");
    return Val{size_one, error_type(), as_place, false};
  }
  // The returned reference is the element's address, the way a
  // dereference names the place a pointer points at, and the element
  // belongs to whoever owns the receiver.
  const ir::TypeIdx element =
      builder.ref_types()[builder.types()[info.ret.idx].as_ref()].pointee;
  const Val place{to_operand(dst, info.ret), element, true, true, true};
  return as_place ? place : materialize(place);
}

Val Lowerer::emit_spec_call(const analyzer::CheckedModule::CallTarget* target,
                            diag::Span span,
                            Val receiver,
                            Val argument,
                            bool has_argument) {
  const analyzer::CheckedModule& def = pkg.modules[target->module];
  const analyzer::CheckedModule::MethodInfo& info = def.methods[target->index];
  if (!info.item.is_valid() ||
      signature_mentions_param(info.params, info.ret, info.self_type) ||
      (info.item.is_valid() &&
       parametric_fn_by_item_.contains(info.item.idx))) {
    // An operator on a type parameter or a generic item: the call is
    // recorded and the specialization resolves it, with the receiver
    // and the argument carried.
    ir::ParametricCalleeIdx callee = ir::ParametricCalleeIdx::invalid();
    if (!info.item.is_valid()) {
      const str::StringPoolId spec_name =
          info.spec < pkg.specs.size() ? intern_name(pkg.specs[info.spec].name)
                                       : str::INVALID_STRING_POOL_ID;
      callee = parametric_callee_record(
          ir::ParametricCalleeKind::Dispatch, ir::FunctionIdx::invalid(),
          spec_name, intern_name(info.name), {info.self_type});
    } else {
      std::vector<ir::TypeIdx> type_args = receiver_type_args(info.self_type);
      for (const ir::TypeIdx type_arg : info.method_args) {
        type_args.push_back(type_arg);
      }
      callee = generic_callee(info.item, type_args, span);
    }
    if (failed) {
      return Val{size_one, error_type(), false, false};
    }
    std::vector<ir::OperandIdx> ops;
    ops.push_back(arg_for(receiver, info.params[0]));
    if (has_argument) {
      ops.push_back(arg_for(argument, info.params[1]));
    }
    return emit_parametric_call(ops, info.params, info.ret, callee, span);
  }
  if (!comp_positions(info.item).empty()) {
    internal(span, "comp operator method");
    return Val{size_one, error_type(), false, false};
  }
  const ir::FunctionIdx fn = fn_index(
      target->module, info.item, info.name, info.params, info.ret,
      callee_inst(target), std::vector<CompVal>{}, ir::SymbolKind::Method,
      /*extra_generics=*/{}, info.self_type);
  if (!fn.is_valid()) {
    return Val{size_one, error_type(), false, false};
  }
  std::vector<ir::OperandIdx> ops;
  ops.push_back(builder.operand(ir::Operand::from_function(
      fn, builder.primitive(ir::TypeTag::Function))));
  ops.push_back(arg_for(receiver, info.params[0]));
  if (has_argument) {
    ops.push_back(arg_for(argument, info.params[1]));
  }
  const ir::RegisterIdx dst = emit(ir::Opcode::Call, info.ret, ops);
  return Val{to_operand(dst, info.ret), info.ret, false, false};
}

Val Lowerer::lower_spec_binary(
    ast::ExprIdx expr,
    const analyzer::CheckedModule::CallTarget* target) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprBinary& bin = node.payload.get<ast::ExprBinary>();
  const analyzer::CheckedModule& def = pkg.modules[target->module];
  const analyzer::CheckedModule::MethodInfo& info = def.methods[target->index];
  // `eq` takes both operands by shared reference, so a rooted place is
  // borrowed and anything else is materialized into one; an arithmetic
  // method reads them by value.
  Val receiver = is_ref_tag(tag_of(info.params[0])) && is_rooted_place(bin.lhs)
                     ? place_addr(bin.lhs)
                     : lower_moved(bin.lhs, nullptr);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  Val argument = is_ref_tag(tag_of(info.params[1])) && is_rooted_place(bin.rhs)
                     ? place_addr(bin.rhs)
                     : lower_moved(bin.rhs, nullptr);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  const Val result = emit_spec_call(target, node.span, receiver, argument,
                                    /*has_argument=*/true);
  if (failed) {
    return Val{size_one, error_type(), false, false};
  }
  if (bin.op == ast::BinaryOp::NotEq) {
    const ir::RegisterIdx negated =
        emit(ir::Opcode::Not, result.type, {result.op});
    return Val{to_operand(negated, result.type), result.type, false, false};
  }
  return result;
}

Val Lowerer::lower_spec_unary(
    ast::ExprIdx expr,
    const analyzer::CheckedModule::CallTarget* target) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprUnary& unary = node.payload.get<ast::ExprUnary>();
  const analyzer::CheckedModule& def = pkg.modules[target->module];
  const analyzer::CheckedModule::MethodInfo& info = def.methods[target->index];
  Val receiver =
      is_ref_tag(tag_of(info.params[0])) && is_rooted_place(unary.inner)
          ? place_addr(unary.inner)
          : lower_moved(unary.inner, nullptr);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  const Val argument{size_one, error_type(), false, false};
  return emit_spec_call(target, node.span, receiver, argument,
                        /*has_argument=*/false);
}

Val Lowerer::lower_spec_ordering(
    ast::ExprIdx expr,
    const analyzer::CheckedModule::CallTarget* target,
    ast::BinaryOp op) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprBinary& bin = node.payload.get<ast::ExprBinary>();
  const analyzer::CheckedModule& def = pkg.modules[target->module];
  const analyzer::CheckedModule::MethodInfo& info = def.methods[target->index];
  Val receiver = is_ref_tag(tag_of(info.params[0])) && is_rooted_place(bin.lhs)
                     ? place_addr(bin.lhs)
                     : lower_moved(bin.lhs, nullptr);
  if (failed) {
    return Val{size_one, error_type(), false, false};
  }
  Val argument = is_ref_tag(tag_of(info.params[1])) && is_rooted_place(bin.rhs)
                     ? place_addr(bin.rhs)
                     : lower_moved(bin.rhs, nullptr);
  if (failed) {
    return Val{size_one, error_type(), false, false};
  }
  const Val call = emit_spec_call(target, node.span, receiver, argument,
                                  /*has_argument=*/true);
  if (failed) {
    return Val{size_one, error_type(), false, false};
  }
  // The result is an `Option<Ordering>`: the option's discriminant
  // says whether the pair compares at all, and the payload's own
  // discriminant names the outcome.
  Val slot = call.address ? call : address_of(call);
  if (failed) {
    return Val{size_one, error_type(), false, false};
  }
  const ir::TypeIdx option_ty = call.type;
  const ir::TypeIdx option_origin = canonical_type(option_ty);
  u32 some = 0;
  if (!variant_index(option_origin, "Some", some)) {
    internal(node.span, "comparison without Option::Some");
    return Val{size_one, error_type(), false, false};
  }
  const std::vector<ir::TypeIdx> payloads =
      variant_payload(option_origin, some);
  if (payloads.size() != 1) {
    internal(node.span, "comparison payload arity");
    return Val{size_one, error_type(), false, false};
  }
  const ir::TypeIdx ordering_ty = canonical_type(payloads[0]);
  u32 less = 0;
  u32 equal = 0;
  u32 greater = 0;
  if (!variant_index(ordering_ty, "Less", less) ||
      !variant_index(ordering_ty, "Equal", equal) ||
      !variant_index(ordering_ty, "Greater", greater)) {
    internal(node.span, "comparison without an ordering");
    return Val{size_one, error_type(), false, false};
  }
  const ir::TypeIdx boolean = builder.primitive(ir::TypeTag::I1);
  const Val tag = load_disc(slot);
  const ir::RegisterIdx is_some =
      emit(ir::Opcode::Eq, boolean, {use_value(tag), disc_operand(some)});
  // The comparison's ordering sits in the payload field; its address
  // is the backend's, and its own discriminant comes first.
  const ir::TypeIdx i32_ty = builder.primitive(ir::TypeTag::I32);
  const ir::RegisterIdx ordering_addr =
      enum_field_addr(slot, option_origin, some, 0);
  const ir::RegisterIdx disc = emit(ir::Opcode::EnumTagLoad, i32_ty,
                                    {to_operand(ordering_addr, option_origin)});
  const Val outcome{to_operand(disc, i32_ty), i32_ty, false, false};
  const ir::RegisterIdx is_less =
      emit(ir::Opcode::Eq, boolean, {use_value(outcome), disc_operand(less)});
  const ir::RegisterIdx is_equal =
      emit(ir::Opcode::Eq, boolean, {use_value(outcome), disc_operand(equal)});
  const ir::RegisterIdx is_greater = emit(
      ir::Opcode::Eq, boolean, {use_value(outcome), disc_operand(greater)});
  ir::RegisterIdx within = is_equal;
  switch (op) {
    case ast::BinaryOp::Lt: within = is_less; break;
    case ast::BinaryOp::Gt: within = is_greater; break;
    case ast::BinaryOp::LtEq:
      within =
          emit(ir::Opcode::Or, boolean,
               {to_operand(is_less, boolean), to_operand(is_equal, boolean)});
      break;
    case ast::BinaryOp::GtEq:
      within = emit(
          ir::Opcode::Or, boolean,
          {to_operand(is_greater, boolean), to_operand(is_equal, boolean)});
      break;
    default: break;
  }
  // A `None` makes every comparison false.
  const ir::RegisterIdx result =
      emit(ir::Opcode::And, boolean,
           {to_operand(is_some, boolean), to_operand(within, boolean)});
  return Val{to_operand(result, boolean), boolean, false, false};
}

// Address of `base.name`: sees through references to the nominal
// carrying the field. Works for values and places alike.
Val Lowerer::field_addr(Val base, std::string_view name, diag::Span span) {
  ir::OperandIdx ptr_op = size_one;
  ir::TypeIdx struct_ty = error_type();
  const ir::TypeTag tag = tag_of(base.type);
  // A field of a place reached through a reference is borrowed too: the
  // value it holds belongs to whoever owns the referent.
  bool borrowed = base.borrowed;
  if (base.address && !is_ref_tag(tag)) {
    ptr_op = base.op;
    struct_ty = base.type;
  } else if (base.address || is_ref_tag(tag)) {
    const Val material = materialize(base);
    ptr_op = material.op;
    struct_ty = builder.state()
                    .ref_types[builder.state().types[base.type].as_ref()]
                    .pointee;
    if (tag == ir::TypeTag::Ref || tag == ir::TypeTag::MutRef) {
      borrowed = true;
    }
  } else {
    const Val spilled = address_of(base);
    ptr_op = spilled.op;
    struct_ty = base.type;
  }
  u32 index = 0;
  if (tag_of(struct_ty) == ir::TypeTag::Tuple) {
    bool digits = !name.empty();
    for (char c : name) {
      if (c < '0' || c > '9') {
        digits = false;
        break;
      }
      index = index * 10 + static_cast<u32>(c - '0');
    }
    if (!digits) {
      internal(span, "field without declaration");
      return Val{size_one, error_type(), true, false};
    }
  } else if (!struct_field_index(struct_ty, name, index)) {
    internal(span, "field without declaration");
    return Val{size_one, error_type(), true, false};
  }
  const ir::TypeIdx field_type = field_type_of(struct_ty, index, span);
  const ir::RegisterIdx gep =
      emit(ir::Opcode::GetElementPtr, field_type,
           {ptr_op, zero_i32, index_operand(index)}, {.inbounds = true});
  return Val{to_operand(gep, field_type), field_type, true, base.place,
             borrowed};
}

Val Lowerer::lower_struct(ast::ExprIdx expr) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ir::TypeIdx struct_type = expr_type(expr);
  if (tag_of(struct_type) != ir::TypeTag::Struct) {
    internal(node.span, "struct without type");
    return Val{size_one, error_type(), false, false};
  }
  if (is_zst(struct_type)) {
    return Val{size_one, struct_type, false, false};
  }
  const ir::RegisterIdx addr =
      emit(ir::Opcode::Alloca, struct_type, {size_one});
  u32 field_count = 0;
  // The same table `struct_field_index` reads: a structure's shape is recorded
  // where the structure is, so the walk this replaced asked the package how
  // many fields one structure has.
  const auto shape = structs_.find(struct_type.idx);
  if (shape != structs_.end()) {
    field_count = static_cast<u32>(shape->second->fields.size());
  }
  std::vector<bool> seen(field_count, false);
  for (const ast::ExprFieldInit& field :
       node.payload.get<ast::ExprStruct>().init) {
    u32 index = 0;
    if (!struct_field_index(struct_type, field.name.name, index)) {
      internal(field.name.span, "field without declaration");
      return Val{size_one, error_type(), false, false};
    }
    seen[index] = true;
    const ir::TypeIdx element_type =
        field_type_of(struct_type, index, ast.exprs[field.value].span);
    Val value = lower_moved(field.value, &element_type);
    if (failed || terminated_cur()) {
      return stopped_value();
    }
    const ir::RegisterIdx gep =
        emit(ir::Opcode::GetElementPtr, element_type,
             {to_operand(addr, struct_type), zero_i32, index_operand(index)});
    emit_void(ir::Opcode::Store,
              {use_value(value), to_operand(gep, element_type)});
  }
  if (node.payload.get<ast::ExprStruct>().base_expr.is_valid()) {
    Val base =
        lower_expr(node.payload.get<ast::ExprStruct>().base_expr, nullptr);
    if (failed || terminated_cur()) {
      return stopped_value();
    }
    Val base_addr = address_of(base);
    // Each base field ends in its own place: one the initializer did
    // not write moves into the result, and one it did is dropped where
    // it stands. The base is then fully spent, so its own drop has
    // nothing left to end.
    const bool base_place = base_addr.place;
    for (u32 i = 0; i < static_cast<u32>(seen.size()); ++i) {
      const ir::TypeIdx element_type = field_type_of(struct_type, i, node.span);
      const ir::RegisterIdx src =
          emit(ir::Opcode::GetElementPtr, element_type,
               {base_addr.op, zero_i32, index_operand(i)}, {.inbounds = true});
      const ir::OperandIdx src_op = to_operand(src, element_type);
      if (seen[i]) {
        // The initializer wrote this field, so the base's copy ends here.
        if (may_end(element_type)) {
          record_drop_in_place(src_op, element_type, node.span);
        }
        continue;
      }
      const ir::RegisterIdx loaded =
          emit(ir::Opcode::Load, element_type, {src_op});
      const ir::RegisterIdx dst =
          emit(ir::Opcode::GetElementPtr, element_type,
               {to_operand(addr, struct_type), zero_i32, index_operand(i)},
               {.inbounds = true});
      emit_void(ir::Opcode::Store, {to_operand(loaded, element_type),
                                    to_operand(dst, element_type)});
      // The field moves out of the base into the result.
      mark_move(Val{src_op, element_type, true, base_place});
    }
  }
  return Val{to_operand(addr, struct_type), struct_type, true, false};
}

Val Lowerer::lower_tuple(ast::ExprIdx expr) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprTuple& tuple = node.payload.get<ast::ExprTuple>();
  if (tuple.elements.empty()) {
    return Val{size_one, builder.primitive(ir::TypeTag::Void), false, false};
  }
  const ir::TypeIdx tuple_type = expr_type(expr);
  if (tag_of(tuple_type) != ir::TypeTag::Tuple) {
    internal(node.span, "tuple without type");
    return Val{size_one, error_type(), false, false};
  }
  // A copy, not a reference: lowering an element can intern a type and
  // grow the tuple table under it.
  const ir::TupleType shape =
      builder.state().tuple_types[builder.state().types[tuple_type].as_tuple()];
  if (is_zst(tuple_type)) {
    return Val{size_one, tuple_type, false, false};
  }
  const ir::RegisterIdx addr = emit(ir::Opcode::Alloca, tuple_type, {size_one});
  for (u32 i = 0; i < static_cast<u32>(tuple.elements.size()) && !failed; ++i) {
    const ir::TypeIdx* element_expected = nullptr;
    ir::TypeIdx element_type = error_type();
    if (i < shape.elements.size()) {
      element_type = shape.elements[i];
      element_expected = &element_type;
    }
    Val value = lower_moved(tuple.elements[i], element_expected);
    if (failed || terminated_cur()) {
      return stopped_value();
    }
    const ir::TypeIdx stored =
        i < shape.elements.size() ? shape.elements[i] : value.type;
    const ir::RegisterIdx gep =
        emit(ir::Opcode::GetElementPtr, stored,
             {to_operand(addr, tuple_type), zero_i32, index_operand(i)});
    emit_void(ir::Opcode::Store, {use_value(value), to_operand(gep, stored)});
  }
  if (failed) {
    return Val{size_one, error_type(), false, false};
  }
  return Val{to_operand(addr, tuple_type), tuple_type, true, false};
}

// The u8 operand a repeat fills its elements with, when one byte
// covers every byte of an element: a one-byte element's own bits, or a
// wider element's value whose bytes are all equal. Absent means the
// element stores stay, which alone can place a value the fill cannot.
std::optional<ir::OperandIdx> Lowerer::repeat_fill_byte(Val value,
                                                        ir::TypeIdx element) {
  const u64 size = ir::type_layout(builder.state(), element, width).size;
  if (size == 0 || size > 8) {
    return std::nullopt;
  }
  const ir::TypeTag tag = tag_of(element);
  const ir::Operand& operand = builder.state().operands[value.op];
  if (!operand.is<ir::ImmutableIdx>()) {
    if (size != 1 || !is_integer_type(tag) ||
        !is_integer_type(tag_of(value.type))) {
      return std::nullopt;
    }
    if (tag_of(value.type) == ir::TypeTag::U8) {
      return use_value(value);
    }
    const ir::TypeIdx u8_ty = builder.primitive(ir::TypeTag::U8);
    const ir::RegisterIdx casted =
        emit(ir::Opcode::TypeCast, u8_ty, {use_value(value)});
    if (failed) {
      return std::nullopt;
    }
    return to_operand(casted, u8_ty);
  }
  if (!is_integer_type(tag) && !is_float_type(tag)) {
    return std::nullopt;
  }
  const u64 bits =
      builder.state().immutables[operand.as_immutable()].as_u64_bits(tag);
  const u64 mask = size == 8 ? ~u64{0} : ((u64{1} << (8 * size)) - 1);
  const u64 byte = bits & 0xFF;
  if ((bits & mask) != ((byte * 0x0101010101010101ULL) & mask)) {
    return std::nullopt;
  }
  return int_operand(byte, builder.primitive(ir::TypeTag::U8));
}

Val Lowerer::lower_array(ast::ExprIdx expr) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprArray& array = node.payload.get<ast::ExprArray>();
  const ir::TypeIdx array_type = expr_type(expr);
  if (tag_of(array_type) != ir::TypeTag::Array) {
    internal(node.span, "array without type");
    return Val{size_one, error_type(), false, false};
  }
  // A copy, not a reference: lowering an element can intern a type and
  // grow the array table under it.
  const ir::ArrayType shape =
      builder.state().array_types[builder.state().types[array_type].as_array()];
  if (is_zst(array_type)) {
    // The elements still have to be evaluated for their effects, but
    // no slot stores them: a zero-sized array is a placeholder too.
    if (array.repeat.is_valid()) {
      (void)lower_moved(array.repeat, &shape.element);
    } else {
      for (u32 i = 0; i < static_cast<u32>(array.elements.size()) && !failed;
           ++i) {
        (void)lower_moved(array.elements[i], &shape.element);
      }
    }
    if (failed) {
      return Val{size_one, error_type(), false, false};
    }
    return Val{size_one, array_type, false, false};
  }
  const ir::RegisterIdx addr = emit(ir::Opcode::Alloca, array_type, {size_one});
  if (array.repeat.is_valid()) {
    if (shape.count == 0) {
      return Val{to_operand(addr, array_type), array_type, true, false};
    }
    Val value = lower_moved(array.repeat, &shape.element);
    if (failed || terminated_cur()) {
      return stopped_value();
    }
    // One fill replaces the element stores when a byte pattern covers
    // the element: a block carrying a store per element costs LLVM's
    // store merging more than it costs the backend.
    const std::optional<ir::OperandIdx> fill =
        is_copy(shape.element) ? repeat_fill_byte(value, shape.element)
                               : std::nullopt;
    if (failed) {
      return Val{size_one, error_type(), false, false};
    }
    if (fill.has_value()) {
      const ir::RegisterIdx first =
          emit(ir::Opcode::GetElementPtr, shape.element,
               {to_operand(addr, array_type), zero_i32, index_operand(0)},
               {.inbounds = true});
      const u64 size =
          ir::type_layout(builder.state(), shape.element, width).size;
      emit_void(ir::Opcode::Memset,
                {to_operand(first, shape.element), *fill,
                 int_operand(size * shape.count, usize_type())});
      if (failed) {
        return Val{size_one, error_type(), false, false};
      }
      return Val{to_operand(addr, array_type), array_type, true, false};
    }
    const ir::OperandIdx stored = use_value(value);
    const ir::RegisterIdx first =
        emit(ir::Opcode::GetElementPtr, shape.element,
             {to_operand(addr, array_type), zero_i32, index_operand(0)},
             {.inbounds = true});
    emit_void(ir::Opcode::Store, {stored, to_operand(first, shape.element)});
    // Every slot past the first copies slots already written, so the
    // written prefix doubles instead of holding a store per slot: a
    // count no literal spells leaves the block the size of a store.
    const u64 element_size =
        ir::type_layout(builder.state(), shape.element, width).size;
    if (element_size != 0) {
      const ir::TypeIdx slot_ref = builder.reference_type(shape.element, false);
      for (u64 filled = 1; filled < shape.count && !failed;) {
        // The chunk starts where the written prefix ends, so the two
        // ranges a copy names never overlap.
        const u64 chunk = std::min(filled, shape.count - filled);
        const ir::RegisterIdx dst =
            emit(ir::Opcode::GetElementPtr, shape.element,
                 {to_operand(addr, array_type), zero_i32,
                  int_operand(filled, usize_type())},
                 {.inbounds = true});
        emit_void(ir::Opcode::Memcopy,
                  {to_operand(dst, slot_ref), to_operand(first, slot_ref),
                   int_operand(element_size * chunk, usize_type())});
        filled += chunk;
      }
    }
  } else {
    if (shape.count != array.elements.size()) {
      internal(node.span, "array arity");
      return Val{size_one, error_type(), false, false};
    }
    for (u32 i = 0; i < static_cast<u32>(array.elements.size()) && !failed;
         ++i) {
      Val value = lower_moved(array.elements[i], &shape.element);
      if (failed || terminated_cur()) {
        return stopped_value();
      }
      const ir::RegisterIdx gep =
          emit(ir::Opcode::GetElementPtr, shape.element,
               {to_operand(addr, array_type), zero_i32, index_operand(i)},
               {.inbounds = true});
      emit_void(ir::Opcode::Store,
                {use_value(value), to_operand(gep, shape.element)});
    }
  }
  if (failed) {
    return Val{size_one, error_type(), false, false};
  }
  return Val{to_operand(addr, array_type), array_type, true, false};
}

ir::Opcode Lowerer::int_binop(ast::BinaryOp op, ir::TypeTag tag) {
  switch (op) {
    case ast::BinaryOp::Add: return ir::Opcode::IntAdd;
    case ast::BinaryOp::Sub: return ir::Opcode::IntSub;
    case ast::BinaryOp::Mul: return ir::Opcode::IntMul;
    case ast::BinaryOp::Div:
      return ir::is_unsigned_integer_type(tag) ? ir::Opcode::UintDiv
                                               : ir::Opcode::IntDiv;
    case ast::BinaryOp::Mod:
      return ir::is_unsigned_integer_type(tag) ? ir::Opcode::UintRem
                                               : ir::Opcode::IntRem;
    case ast::BinaryOp::BitAnd: return ir::Opcode::And;
    case ast::BinaryOp::BitOr: return ir::Opcode::Or;
    case ast::BinaryOp::BitXor: return ir::Opcode::Xor;
    case ast::BinaryOp::Shl: return ir::Opcode::ShiftLeft;
    case ast::BinaryOp::Shr:
      return ir::is_unsigned_integer_type(tag)
                 ? ir::Opcode::LogicalShiftRight
                 : ir::Opcode::ArithmeticShiftRight;
    default: return ir::Opcode::Noop;
  }
}

Val Lowerer::lower_int_division(diag::Span span,
                                ast::BinaryOp op,
                                Val lhs,
                                Val rhs,
                                ir::TypeTag tag) {
  const bool unsigned_op = ir::is_unsigned_integer_type(tag);
  const ir::Opcode div_op = int_binop(op, tag);
  const ir::TypeIdx boolean = builder.primitive(ir::TypeTag::I1);
  const ir::OperandIdx zero = int_operand(0, lhs.type);
  // A zero divisor panics here rather than reaching a backend's
  // division by zero, which would be undefined and differ per target.
  const ir::RegisterIdx nonzero =
      emit(ir::Opcode::Ne, boolean, {use_value(rhs), zero});
  const ir::BlockIdx ok_block = reserve_block();
  const ir::BlockIdx bad_block = reserve_block();
  emit_cond_br(to_operand(nonzero, boolean), ok_block, bad_block);
  switch_to(bad_block);
  emit_panic(span, str_operand("division by zero"));
  switch_to(ok_block);
  if (failed) {
    return Val{size_one, error_type(), false, false};
  }
  if (unsigned_op) {
    const ir::RegisterIdx dst =
        emit(div_op, lhs.type, {use_value(lhs), use_value(rhs)});
    return Val{to_operand(dst, lhs.type), lhs.type, false, false};
  }
  // `MIN / -1` would overflow; the language wraps it, matching
  // compile-time evaluation, so the divisor rides as one and the
  // wrapping negation (or the zero remainder) is selected instead.
  const ir::OperandIdx minus_one = int_operand(~static_cast<u64>(0), lhs.type);
  const ir::RegisterIdx negated =
      emit(ir::Opcode::Eq, boolean, {use_value(rhs), minus_one});
  const ir::RegisterIdx safe = emit(
      ir::Opcode::Select, lhs.type,
      {to_operand(negated, boolean), int_operand(1, lhs.type), use_value(rhs)});
  const ir::RegisterIdx quotient =
      emit(div_op, lhs.type, {use_value(lhs), to_operand(safe, lhs.type)});
  const ir::OperandIdx wrapped =
      op == ast::BinaryOp::Div
          ? to_operand(
                emit(ir::Opcode::IntSubWrap, lhs.type, {zero, use_value(lhs)}),
                lhs.type)
          : zero;
  const ir::RegisterIdx result = emit(
      ir::Opcode::Select, lhs.type,
      {to_operand(negated, boolean), wrapped, to_operand(quotient, lhs.type)});
  return Val{to_operand(result, lhs.type), lhs.type, false, false};
}

// Exponentiation by squaring. The result and the base ride one slot
// each and the exponent walks down its bits: a set bit multiplies the
// result by the base, and a surviving exponent squares the base before
// the next bit. Every intermediate is a smaller power of the same base,
// so an overflow check fires exactly when the mathematical result does
// not fit, whatever path the squaring took. A negative exponent never
// had an integer answer, and panics instead of reaching a backend.
Val Lowerer::lower_int_power(diag::Span span,
                             Val lhs,
                             Val rhs,
                             ir::TypeTag tag) {
  const ir::TypeIdx boolean = builder.primitive(ir::TypeTag::I1);
  const ir::OperandIdx zero = int_operand(0, lhs.type);
  if (ir::is_signed_integer_type(tag)) {
    const ir::RegisterIdx negative =
        emit(ir::Opcode::Lt, boolean, {use_value(rhs), zero});
    const ir::BlockIdx ok_block = reserve_block();
    const ir::BlockIdx bad_block = reserve_block();
    emit_cond_br(to_operand(negative, boolean), bad_block, ok_block);
    switch_to(bad_block);
    emit_panic(span, str_operand("negative exponent"));
    switch_to(ok_block);
    if (failed) {
      return Val{size_one, error_type(), false, false};
    }
  }
  const ir::OperandIdx one = int_operand(1, lhs.type);
  Val result = result_slot(lhs.type, span);
  Val base = result_slot(lhs.type, span);
  Val exponent = result_slot(lhs.type, span);
  store_result(result, Val{one, lhs.type, false, false});
  store_result(base, lhs);
  store_result(exponent, rhs);
  const ir::BlockIdx head_block = reserve_block();
  const ir::BlockIdx body_block = reserve_block();
  const ir::BlockIdx odd_block = reserve_block();
  const ir::BlockIdx square_block = reserve_block();
  const ir::BlockIdx square_mul_block = reserve_block();
  const ir::BlockIdx done_block = reserve_block();
  emit_br(head_block);
  switch_to(head_block);
  const ir::RegisterIdx remaining =
      emit(ir::Opcode::Load, lhs.type, {exponent.op});
  const ir::RegisterIdx exhausted =
      emit(ir::Opcode::Eq, boolean, {to_operand(remaining, lhs.type), zero});
  emit_cond_br(to_operand(exhausted, boolean), done_block, body_block);
  switch_to(body_block);
  const ir::RegisterIdx low_bit =
      emit(ir::Opcode::And, lhs.type, {to_operand(remaining, lhs.type), one});
  const ir::RegisterIdx set =
      emit(ir::Opcode::Ne, boolean, {to_operand(low_bit, lhs.type), zero});
  emit_cond_br(to_operand(set, boolean), odd_block, square_block);
  switch_to(odd_block);
  const ir::RegisterIdx held = emit(ir::Opcode::Load, lhs.type, {result.op});
  const ir::RegisterIdx factor = emit(ir::Opcode::Load, lhs.type, {base.op});
  const ir::RegisterIdx grown =
      emit(ir::Opcode::IntMul, lhs.type,
           {to_operand(held, lhs.type), to_operand(factor, lhs.type)});
  store_result(result,
               Val{to_operand(grown, lhs.type), lhs.type, false, false});
  emit_br(square_block);
  switch_to(square_block);
  // A signed exponent is non-negative past the panic above, so an
  // arithmetic halve is exact for it; an unsigned one has no sign to
  // preserve, and an arithmetic halve would loop on its high bit.
  const ir::Opcode halve = ir::is_signed_integer_type(tag)
                               ? ir::Opcode::ArithmeticShiftRight
                               : ir::Opcode::LogicalShiftRight;
  const ir::RegisterIdx halved =
      emit(halve, lhs.type, {to_operand(remaining, lhs.type), one});
  store_result(exponent,
               Val{to_operand(halved, lhs.type), lhs.type, false, false});
  const ir::RegisterIdx last =
      emit(ir::Opcode::Eq, boolean, {to_operand(halved, lhs.type), zero});
  emit_cond_br(to_operand(last, boolean), done_block, square_mul_block);
  switch_to(square_mul_block);
  const ir::RegisterIdx square = emit(ir::Opcode::Load, lhs.type, {base.op});
  const ir::RegisterIdx squared =
      emit(ir::Opcode::IntMul, lhs.type,
           {to_operand(square, lhs.type), to_operand(square, lhs.type)});
  store_result(base,
               Val{to_operand(squared, lhs.type), lhs.type, false, false});
  emit_br(head_block);
  switch_to(done_block);
  return materialize(result);
}

// The element-wise comparison the checker admitted for == and != on a
// tuple or array. A leaf is a scalar or a thin address the backend
// compares; an aggregate recurses over its fields or elements, and
// every leaf comparison has to hold.
Val Lowerer::emit_element_eq(Val lhs, Val rhs, diag::Span span) {
  const ir::TypeTag tag = tag_of(lhs.type);
  const ir::TypeIdx boolean = builder.primitive(ir::TypeTag::I1);
  if (tag != ir::TypeTag::Tuple && tag != ir::TypeTag::Array) {
    const ir::RegisterIdx cmp =
        emit(ir::Opcode::Eq, boolean, {use_value(lhs), use_value(rhs)});
    return Val{to_operand(cmp, boolean), boolean, false, false};
  }
  const Val left = address_of(lhs);
  const Val right = address_of(rhs);
  if (failed) {
    return Val{size_one, boolean, false, false};
  }
  const bool is_array = tag == ir::TypeTag::Array;
  const u32 count =
      is_array
          ? static_cast<u32>(
                builder.state()
                    .array_types[builder.state().types[lhs.type].as_array()]
                    .count)
          : static_cast<u32>(
                builder.state()
                    .tuple_types[builder.state().types[lhs.type].as_tuple()]
                    .elements.size());
  ir::OperandIdx result = bool_operand(true);
  for (u32 i = 0; i < count && !failed; ++i) {
    const ir::TypeIdx field =
        is_array ? builder.state()
                       .array_types[builder.state().types[lhs.type].as_array()]
                       .element
                 : builder.state()
                       .tuple_types[builder.state().types[lhs.type].as_tuple()]
                       .elements[i];
    const ir::RegisterIdx left_field =
        emit(ir::Opcode::GetElementPtr, field,
             {left.op, zero_i32, index_operand(i)}, {.inbounds = true});
    const ir::RegisterIdx right_field =
        emit(ir::Opcode::GetElementPtr, field,
             {right.op, zero_i32, index_operand(i)}, {.inbounds = true});
    if (failed) {
      break;
    }
    const Val left_val{to_operand(left_field, field), field, true, left.place};
    const Val right_val{to_operand(right_field, field), field, true,
                        right.place};
    const Val cmp = emit_element_eq(left_val, right_val, span);
    if (failed) {
      break;
    }
    const ir::RegisterIdx both =
        emit(ir::Opcode::And, boolean, {result, cmp.op});
    result = to_operand(both, boolean);
  }
  return Val{result, boolean, false, false};
}

Val Lowerer::lower_scalar_binary(diag::Span span,
                                 ast::BinaryOp op,
                                 Val lhs,
                                 Val rhs,
                                 ir::TypeTag tag) {
  if (tag == ir::TypeTag::F32 || tag == ir::TypeTag::F64) {
    ir::Opcode float_op = ir::Opcode::FDiv;
    switch (op) {
      case ast::BinaryOp::Add: float_op = ir::Opcode::FAdd; break;
      case ast::BinaryOp::Sub: float_op = ir::Opcode::FSub; break;
      case ast::BinaryOp::Mul: float_op = ir::Opcode::FMul; break;
      case ast::BinaryOp::Div: float_op = ir::Opcode::FDiv; break;
      default:
        // Checking admits only these four on a float; anything else
        // reaching here would silently become a division.
        unsupported(span, "float operator");
        return Val{size_one, error_type(), false, false};
    }
    const ir::RegisterIdx dst =
        emit(float_op, lhs.type, {use_value(lhs), use_value(rhs)});
    return Val{to_operand(dst, lhs.type), lhs.type, false, false};
  }
  // Checking admits `**` on integers only; a float reaching here would
  // have taken the float block's refusal above.
  if (op == ast::BinaryOp::Pow) {
    return lower_int_power(span, lhs, rhs, tag);
  }
  // A shift count rides modulo the type's width, so an overshift has
  // one result instead of a backend-defined one.
  if (op == ast::BinaryOp::Shl || op == ast::BinaryOp::Shr) {
    const ir::RegisterIdx amount = emit(
        ir::Opcode::And, lhs.type,
        {use_value(rhs), int_operand(integer_bits(tag, width) - 1, lhs.type)});
    const ir::RegisterIdx dst =
        emit(int_binop(op, tag), lhs.type,
             {use_value(lhs), to_operand(amount, lhs.type)});
    return Val{to_operand(dst, lhs.type), lhs.type, false, false};
  }
  if (op == ast::BinaryOp::Div || op == ast::BinaryOp::Mod) {
    return lower_int_division(span, op, lhs, rhs, tag);
  }
  const ir::RegisterIdx dst =
      emit(int_binop(op, tag), lhs.type, {use_value(lhs), use_value(rhs)});
  return Val{to_operand(dst, lhs.type), lhs.type, false, false};
}

Val Lowerer::lower_binary(ast::ExprIdx expr) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprBinary& bin = node.payload.get<ast::ExprBinary>();
  if (const analyzer::CheckedModule::CallTarget* target = call_target(expr);
      target != nullptr) {
    if (bin.op == ast::BinaryOp::Gt || bin.op == ast::BinaryOp::Lt ||
        bin.op == ast::BinaryOp::GtEq || bin.op == ast::BinaryOp::LtEq) {
      return lower_spec_ordering(expr, target, bin.op);
    }
    return lower_spec_binary(expr, target);
  }
  // `&&` and `||` are control flow: the right side runs only when the
  // left did not decide. A result slot takes whichever branch ran.
  if (bin.op == ast::BinaryOp::And || bin.op == ast::BinaryOp::Or) {
    const bool is_and = bin.op == ast::BinaryOp::And;
    Val lhs = lower_expr(bin.lhs, nullptr);
    if (failed || terminated_cur()) {
      return stopped_value();
    }
    const ir::TypeIdx boolean = builder.primitive(ir::TypeTag::I1);
    Val slot = result_slot(boolean, node.span);
    store_result(slot, lhs);
    const ir::BlockIdx rhs_block = reserve_block();
    const ir::BlockIdx end_block = reserve_block();
    emit_cond_br(use_value(lhs), is_and ? rhs_block : end_block,
                 is_and ? end_block : rhs_block);
    switch_to(rhs_block);
    Val rhs = lower_expr(bin.rhs, nullptr);
    if (failed || terminated_cur()) {
      return stopped_value();
    }
    store_result(slot, rhs);
    emit_br(end_block);
    switch_to(end_block);
    return materialize(slot);
  }
  // A bare literal defaults its width; lower the non-literal
  // side first so literals coerce to it (checking unified them).
  const bool lhs_literal = ast.exprs[bin.lhs].kind == ast::ExprKind::Literal;
  const bool rhs_literal = ast.exprs[bin.rhs].kind == ast::ExprKind::Literal;
  Val lhs = Val{size_one, error_type(), false, false};
  Val rhs = Val{size_one, error_type(), false, false};
  if (!lhs_literal && !rhs_literal) {
    lhs = lower_moved(bin.lhs, nullptr);
    if (failed || terminated_cur()) {
      return stopped_value();
    }
    rhs = lower_moved(bin.rhs, nullptr);
    if (failed || terminated_cur()) {
      return stopped_value();
    }
  } else if (!lhs_literal) {
    lhs = lower_moved(bin.lhs, nullptr);
    if (failed || terminated_cur()) {
      return stopped_value();
    }
    rhs = lower_expr(bin.rhs, &lhs.type);
    if (failed || terminated_cur()) {
      return stopped_value();
    }
  } else if (!rhs_literal) {
    rhs = lower_moved(bin.rhs, nullptr);
    if (failed || terminated_cur()) {
      return stopped_value();
    }
    lhs = lower_expr(bin.lhs, &rhs.type);
    if (failed || terminated_cur()) {
      return stopped_value();
    }
  } else {
    // Both sides are literals, so neither carries the unified type: the
    // checker's result is the only source for it. Lowering the left
    // with no hint would take its own default (`1 + 2i64` would narrow
    // to i32) and emit an operand the return type cannot hold.
    const ir::TypeIdx unified = expr_type(expr);
    lhs = lower_expr(bin.lhs, &unified);
    if (failed || terminated_cur()) {
      return stopped_value();
    }
    rhs = lower_expr(bin.rhs, &unified);
    if (failed || terminated_cur()) {
      return stopped_value();
    }
  }
  const ir::TypeTag tag = tag_of(lhs.type);
  // The checker admits == and != on a tuple or array when its elements
  // compare directly; the walk below is that comparison.
  if ((bin.op == ast::BinaryOp::Eq || bin.op == ast::BinaryOp::NotEq) &&
      (tag == ir::TypeTag::Tuple || tag == ir::TypeTag::Array)) {
    Val equal = emit_element_eq(lhs, rhs, node.span);
    if (failed) {
      return stopped_value();
    }
    if (bin.op == ast::BinaryOp::NotEq) {
      const ir::RegisterIdx negated =
          emit(ir::Opcode::Not, equal.type, {equal.op});
      equal = Val{to_operand(negated, equal.type), equal.type, false, false};
    }
    return equal;
  }
  if (bin.op == ast::BinaryOp::Eq || bin.op == ast::BinaryOp::NotEq ||
      bin.op == ast::BinaryOp::Gt || bin.op == ast::BinaryOp::Lt ||
      bin.op == ast::BinaryOp::GtEq || bin.op == ast::BinaryOp::LtEq) {
    ir::Opcode op = ir::Opcode::Eq;
    switch (bin.op) {
      case ast::BinaryOp::Eq: op = ir::Opcode::Eq; break;
      case ast::BinaryOp::NotEq: op = ir::Opcode::Ne; break;
      case ast::BinaryOp::Gt: op = ir::Opcode::Gt; break;
      case ast::BinaryOp::Lt: op = ir::Opcode::Lt; break;
      case ast::BinaryOp::GtEq: op = ir::Opcode::Ge; break;
      default: op = ir::Opcode::Le; break;
    }
    const ir::TypeIdx boolean = builder.primitive(ir::TypeTag::I1);
    const ir::RegisterIdx dst =
        emit(op, boolean, {use_value(lhs), use_value(rhs)});
    return Val{to_operand(dst, boolean), boolean, false, false};
  }
  return lower_scalar_binary(node.span, bin.op, lhs, rhs, tag);
}

// Stores an arm value into a result slot (callers skip Void).
void Lowerer::store_result(Val slot, Val value) {
  emit_void(ir::Opcode::Store, {use_value(value), slot.op});
}

// Result slot for joining control-flow values (none for Void or
// Never, whose arms all diverge).
Val Lowerer::result_slot(ir::TypeIdx type, diag::Span span) {
  if (tag_of(type) == ir::TypeTag::Void || tag_of(type) == ir::TypeTag::Never) {
    return Val{size_one, type, false, false};
  }
  const ir::RegisterIdx addr = emit(ir::Opcode::Alloca, type, {size_one});
  (void)span;
  return Val{to_operand(addr, type), type, true, false};
}

// Tests one match arm against a scrutinee address. On success the
// pattern binds at the start of body_block and lowering continues
// there; on failure control jumps to fail_block. Or-patterns expand
// into sibling arms beforehand.
// Whether bind_pattern alone can place a pattern: an irrefutable
// binding, a wildcard, or a destructuring of those. A literal, a
// variant, or an alternative needs a test instead.
// Whether a match scrutinee reads through a reference: a place
// reached by a dereference holds borrowed content.
bool Lowerer::scrutinee_borrowed(ast::ExprIdx expr) const {
  const ast::ExprNode& node = ast.exprs[expr];
  switch (node.kind) {
    case ast::ExprKind::Deref: return true;
    case ast::ExprKind::Field:
      return scrutinee_borrowed(node.payload.get<ast::ExprField>().receiver);
    case ast::ExprKind::Index:
      return scrutinee_borrowed(node.payload.get<ast::ExprIndex>().receiver);
    default: return false;
  }
}

bool Lowerer::pattern_bindable(ast::PatternIdx pattern) const {
  const ast::PatternNode& node = ast.patterns[pattern];
  switch (node.kind) {
    case ast::PatternKind::Wildcard:
    case ast::PatternKind::Ident:
    case ast::PatternKind::Name:
    case ast::PatternKind::MutIdent: return true;
    case ast::PatternKind::Range:
    case ast::PatternKind::Literal: return false;
    case ast::PatternKind::Ref: return pattern_bindable(node.payload.ref.inner);
    case ast::PatternKind::Tuple: {
      if (node.payload.tuple.path.is_valid()) {
        return false;
      }
      for (ast::PatternIdx element : node.payload.tuple.elements) {
        if (!pattern_bindable(element)) {
          return false;
        }
      }
      return true;
    }
    case ast::PatternKind::Struct: {
      for (const ast::FieldPattern& field : node.payload.strukt.fields) {
        if (!pattern_bindable(field.pattern)) {
          return false;
        }
      }
      return true;
    }
    case ast::PatternKind::Or: return false;
  }
  return false;
}

// Tests a run of sub-patterns against their places in order. On the
// first failure it branches to fail; when every test passes it
// branches to body. The caller reaches this in a block that already
// computed the places, and each test runs in the block the previous
// one left current.
void Lowerer::lower_arm_sequence(
    const std::span<const ast::PatternIdx>& patterns,
    const std::vector<Val>& places,
    ir::BlockIdx body,
    ir::BlockIdx fail) {
  for (usize i = 0; i < patterns.size() && !failed; ++i) {
    const ir::BlockIdx next = i + 1 == patterns.size() ? body : reserve_block();
    // A projected field carries a contiguity copy; the test needs the
    // type it stands for (the enum a variant names, the pointee a
    // reference pattern reads).
    const ir::TypeIdx type = canonical_type(places[i].type);
    lower_arm_test(patterns[i],
                   Val{places[i].op, type, places[i].address, places[i].place},
                   type, next, fail);
  }
  if (patterns.empty() && !failed) {
    emit_br(body);
    switch_to(body);
  }
}

void Lowerer::lower_arm_test(ast::PatternIdx pattern,
                             Val scrut_addr,
                             ir::TypeIdx scrut_type,
                             ir::BlockIdx body_block,
                             ir::BlockIdx fail_block) {
  const ast::PatternNode& node = ast.patterns[pattern];
  const diag::Span span = node.span;
  // A variant pattern against a reference scrutinee reads through it:
  // the reference is loaded and the variant is matched in what it names.
  if (node.kind == ast::PatternKind::Tuple &&
      node.payload.tuple.path.is_valid()) {
    const ir::TypeTag scrutinee_tag = tag_of(scrut_type);
    if (scrutinee_tag == ir::TypeTag::Ref ||
        scrutinee_tag == ir::TypeTag::MutRef) {
      const ir::TypeIdx pointee =
          builder.state()
              .ref_types[builder.state().types[scrut_type].as_ref()]
              .pointee;
      Val pointer = materialize(scrut_addr);
      if (failed) {
        return;
      }
      scrut_addr = Val{pointer.op, pointee, true, true};
      scrut_type = pointee;
    }
  }
  // A value whose type declares a destructor cannot be taken apart by a
  // by-value pattern: the destructor consumes the whole value. A
  // reference scrutinee binds by reference and moves nothing.
  if (!arm_borrowed_ &&
      (node.kind == ast::PatternKind::Struct ||
       node.kind == ast::PatternKind::Tuple) &&
      destructure_refused(scrut_type, scrut_addr.op, span)) {
    return;
  }
  switch (node.kind) {
    case ast::PatternKind::Wildcard:
      emit_br(body_block);
      switch_to(body_block);
      return;
    case ast::PatternKind::Ident:
    case ast::PatternKind::Name:
    case ast::PatternKind::MutIdent: {
      if (arm_borrowed_) {
        // A field behind a reference is borrowed, not moved: the
        // place address is already the reference value. The operand
        // carries the place's own type, so it restamps itself as the
        // reference: a backend that reads the operand's type stores
        // the pointer's width, not the pointee's.
        const ir::TypeIdx ref_ty = builder.reference_type(scrut_type, false);
        ir::OperandIdx value = scrut_addr.op;
        const ir::Operand& named = builder.state().operands[value.idx];
        if (named.is<ir::RegisterIdx>()) {
          value = to_operand(named.as_register(), ref_ty);
        }
        bind_pattern(pattern, Val{value, ref_ty, false, false});
        if (failed) {
          return;
        }
        emit_br(body_block);
        switch_to(body_block);
        return;
      }
      // A by-value binding reads the place out, so the move event lands
      // before the load: the place's owner ends nothing of what the
      // binding now owns, on this path and on the one a failed test
      // takes.
      record_move_event(scrut_addr, span);
      bind_pattern(pattern, materialize(scrut_addr));
      if (failed) {
        return;
      }
      emit_br(body_block);
      switch_to(body_block);
      return;
    }
    case ast::PatternKind::Range: {
      const ast::PatternRange& range = node.payload.range;
      Val lo = lower_literal(range.start, &scrut_type);
      if (failed) {
        return;
      }
      Val hi = lower_literal(range.end, &scrut_type);
      if (failed) {
        return;
      }
      Val actual = materialize(scrut_addr);
      if (failed) {
        return;
      }
      const ir::TypeIdx boolean = builder.primitive(ir::TypeTag::I1);
      const ir::RegisterIdx above =
          emit(ir::Opcode::Ge, boolean, {actual.op, lo.op});
      const ir::RegisterIdx below =
          range.inclusive ? emit(ir::Opcode::Le, boolean, {actual.op, hi.op})
                          : emit(ir::Opcode::Lt, boolean, {actual.op, hi.op});
      const ir::RegisterIdx test =
          emit(ir::Opcode::And, boolean,
               {to_operand(above, boolean), to_operand(below, boolean)});
      emit_cond_br(to_operand(test, boolean), body_block, fail_block);
      switch_to(body_block);
      return;
    }
    case ast::PatternKind::Literal: {
      Val expected = lower_literal(node.payload.literal.value, &scrut_type);
      if (failed) {
        return;
      }
      Val actual = materialize(scrut_addr);
      const ir::TypeIdx boolean = builder.primitive(ir::TypeTag::I1);
      const ir::RegisterIdx test =
          emit(ir::Opcode::Eq, boolean, {actual.op, expected.op});
      emit_cond_br(to_operand(test, boolean), body_block, fail_block);
      switch_to(body_block);
      return;
    }
    case ast::PatternKind::Tuple: {
      if (!node.payload.tuple.path.is_valid()) {
        // Plain tuple destructuring (checking validated shape).
        const ir::TupleType& shape =
            builder.state()
                .tuple_types[builder.state().types[scrut_type].as_tuple()];
        const std::span<const ast::PatternIdx> elements =
            node.payload.tuple.elements;
        bool bindable = true;
        bool has_or = false;
        for (ast::PatternIdx element : elements) {
          bindable = bindable && pattern_bindable(element);
          has_or = has_or || ast.patterns[element].kind == ast::PatternKind::Or;
        }
        if ((bindable || has_or) && !arm_borrowed_) {
          // Every field is a binding, or an alternative still needs
          // its nesting diagnostic from bind_pattern.
          for (u32 i = 0; i < static_cast<u32>(elements.size()) && !failed;
               ++i) {
            if (arm_borrowed_ &&
                ast.patterns[elements[i]].kind == ast::PatternKind::Wildcard) {
              // A borrowed field is the owner to end and nothing to
              // bind.
              continue;
            }
            const ir::RegisterIdx gep =
                emit(ir::Opcode::GetElementPtr, shape.elements[i],
                     {scrut_addr.op, zero_i32, index_operand(i)},
                     {.inbounds = true});
            bind_pattern(elements[i],
                         Val{to_operand(gep, shape.elements[i]),
                             shape.elements[i], true, scrut_addr.place});
            if (failed) {
              return;
            }
          }
          emit_br(body_block);
          switch_to(body_block);
          return;
        }
        // A refutable field is a test, not a binding: project every
        // field first and chain the tests to the fail block.
        std::vector<Val> places;
        places.reserve(elements.size());
        for (u32 i = 0; i < static_cast<u32>(elements.size()) && !failed; ++i) {
          const ir::RegisterIdx gep = emit(
              ir::Opcode::GetElementPtr, shape.elements[i],
              {scrut_addr.op, zero_i32, index_operand(i)}, {.inbounds = true});
          places.push_back(Val{to_operand(gep, shape.elements[i]),
                               shape.elements[i], true, scrut_addr.place});
        }
        if (failed) {
          return;
        }
        lower_arm_sequence(elements, places, body_block, fail_block);
        return;
      }
      if (ast.paths[node.payload.tuple.path].segments.empty()) {
        internal(span, "variant without name");
        return;
      }
      u32 variant = 0;
      if (!variant_index(
              scrut_type,
              ast.paths[node.payload.tuple.path].segments.back().name,
              variant)) {
        internal(span, "variant without declaration");
        return;
      }
      const std::vector<ir::TypeIdx> payloads =
          variant_payload(scrut_type, variant);
      const std::span<const ast::PatternIdx> elements =
          node.payload.tuple.elements;
      if (payloads.size() != elements.size()) {
        internal(span, "variant arity");
        return;
      }
      bool bindable = true;
      bool has_or = false;
      for (ast::PatternIdx element : elements) {
        bindable = bindable && pattern_bindable(element);
        has_or = has_or || ast.patterns[element].kind == ast::PatternKind::Or;
      }
      // A refutable payload tests in a block of its own; an irrefutable
      // one binds straight into the body, as before.
      const bool test_payloads = !is_unit_payload(payloads) &&
                                 (arm_borrowed_ || (!bindable && !has_or));
      const ir::BlockIdx bind_block =
          test_payloads ? reserve_block() : body_block;
      Val tag = load_disc(scrut_addr);
      const ir::TypeIdx boolean = builder.primitive(ir::TypeTag::I1);
      const ir::RegisterIdx test =
          emit(ir::Opcode::Eq, boolean, {tag.op, disc_operand(variant)});
      emit_cond_br(to_operand(test, boolean), bind_block, fail_block);
      switch_to(bind_block);
      if (is_unit_payload(payloads)) {
        for (usize i = 0; i < payloads.size() && !failed; ++i) {
          bind_pattern(elements[i], void_value());
        }
        return;
      }
      const ir::TypeIdxRange fields = variant_fields(scrut_type, variant);
      if (!test_payloads) {
        for (usize i = 0; i < payloads.size() && !failed; ++i) {
          if (arm_borrowed_ &&
              ast.patterns[elements[i]].kind == ast::PatternKind::Wildcard) {
            // A borrowed scrutinee keeps its payloads; a wildcard binds
            // nothing to load and nothing to end.
            continue;
          }
          if (ast.patterns[elements[i]].kind == ast::PatternKind::Wildcard &&
              may_end(fields[i])) {
            // The arm discards this payload: end it in place rather than
            // loading a copy nothing owns. Under a guard the end waits
            // for the arm's commit, the way the bindings a false guard
            // leaves do.
            const ir::RegisterIdx addr = enum_field_addr(
                scrut_addr, scrut_type, variant, static_cast<u32>(i));
            if (guard_arm_) {
              guarded_discards_.push_back(Val{to_operand(addr, fields[i]),
                                              fields[i], true,
                                              scrut_addr.place});
            } else {
              record_drop_in_place(to_operand(addr, fields[i]), fields[i],
                                   span);
            }
            continue;
          }
          const ir::RegisterIdx payload = enum_field_addr(
              scrut_addr, scrut_type, variant, static_cast<u32>(i));
          // A by-value binding reads the payload out, so the move event
          // lands before the load: the enum's own end skips what the
          // binding now owns.
          record_move_event(Val{to_operand(payload, fields[i]), fields[i], true,
                                scrut_addr.place},
                            span);
          const ir::RegisterIdx loaded = emit(ir::Opcode::Load, fields[i],
                                              {to_operand(payload, fields[i])});
          bind_pattern(elements[i], Val{to_operand(loaded, fields[i]),
                                        fields[i], false, false});
        }
        return;
      }
      // Refutable payloads: project every field first, test in turn, and
      // end a discarded destructible payload once the arm commits, so a
      // later failure never ends a payload the scrutinee still owns.
      std::vector<ir::RegisterIdx> addrs;
      std::vector<Val> places;
      std::vector<bool> discard;
      addrs.reserve(payloads.size());
      places.reserve(payloads.size());
      discard.reserve(payloads.size());
      for (u32 i = 0; i < static_cast<u32>(payloads.size()) && !failed; ++i) {
        const ir::RegisterIdx addr =
            enum_field_ref_addr(scrut_addr, scrut_type, variant, i);
        addrs.push_back(addr);
        discard.push_back(!arm_borrowed_ &&
                          ast.patterns[elements[i]].kind ==
                              ast::PatternKind::Wildcard &&
                          may_end(payloads[i]));
        places.push_back(Val{to_operand(addr, payloads[i]), payloads[i], true,
                             scrut_addr.place});
      }
      if (failed) {
        return;
      }
      bool any_discard = false;
      for (bool d : discard) {
        any_discard = any_discard || d;
      }
      const ir::BlockIdx commit = any_discard ? reserve_block() : body_block;
      lower_arm_sequence(elements, places, commit, fail_block);
      if (any_discard && !failed) {
        switch_to(commit);
        for (u32 i = 0; i < static_cast<u32>(payloads.size()); ++i) {
          if (discard[i]) {
            record_drop_in_place(to_operand(addrs[i], payloads[i]), payloads[i],
                                 span);
          }
        }
        emit_br(body_block);
        switch_to(body_block);
      }
      return;
    }
    case ast::PatternKind::Struct: {
      const std::span<const ast::FieldPattern> fields =
          node.payload.strukt.fields;
      bool bindable = true;
      bool has_or = false;
      for (const ast::FieldPattern& field : fields) {
        bindable = bindable && pattern_bindable(field.pattern);
        has_or =
            has_or || ast.patterns[field.pattern].kind == ast::PatternKind::Or;
      }
      if ((bindable || has_or) && !arm_borrowed_) {
        for (const ast::FieldPattern& field : fields) {
          if (arm_borrowed_ &&
              ast.patterns[field.pattern].kind == ast::PatternKind::Wildcard) {
            // A borrowed field is the owner to end and nothing to bind.
            continue;
          }
          u32 index = 0;
          if (!struct_field_index(scrut_type, field.name.name, index)) {
            internal(field.name.span, "pattern field without declaration");
            return;
          }
          const ir::TypeIdx field_type = field_type_of(scrut_type, index, span);
          const ir::RegisterIdx gep =
              emit(ir::Opcode::GetElementPtr, field_type,
                   {scrut_addr.op, zero_i32, index_operand(index)});
          bind_pattern(field.pattern, Val{to_operand(gep, field_type),
                                          field_type, true, scrut_addr.place});
          if (failed) {
            return;
          }
        }
        emit_br(body_block);
        switch_to(body_block);
        return;
      }
      std::vector<ast::PatternIdx> patterns;
      std::vector<Val> places;
      patterns.reserve(fields.size());
      places.reserve(fields.size());
      for (const ast::FieldPattern& field : fields) {
        u32 index = 0;
        if (!struct_field_index(scrut_type, field.name.name, index)) {
          internal(field.name.span, "pattern field without declaration");
          return;
        }
        const ir::TypeIdx field_type = field_type_of(scrut_type, index, span);
        const ir::RegisterIdx gep =
            emit(ir::Opcode::GetElementPtr, field_type,
                 {scrut_addr.op, zero_i32, index_operand(index)});
        patterns.push_back(field.pattern);
        places.push_back(Val{to_operand(gep, field_type), field_type, true,
                             scrut_addr.place});
      }
      if (failed) {
        return;
      }
      lower_arm_sequence(patterns, places, body_block, fail_block);
      return;
    }
    case ast::PatternKind::Ref: {
      Val loaded = materialize(scrut_addr);
      bind_pattern(pattern, loaded);
      if (failed) {
        return;
      }
      emit_br(body_block);
      switch_to(body_block);
      return;
    }
    case ast::PatternKind::Or:
      internal(span, "or-pattern without expansion");
      return;
  }
}

// Expands or-pattern alternatives into sibling (pattern, body) arms
// sharing one body; checking required identical bindings.
void Lowerer::expand_or_arms(
    const ast::ExprMatchArm& arm,
    std::vector<std::pair<ast::PatternIdx, ast::ExprIdx>>& out) {
  if (ast.patterns[arm.pattern].kind != ast::PatternKind::Or) {
    out.emplace_back(arm.pattern, arm.body);
    return;
  }
  for (ast::PatternIdx alt :
       ast.patterns[arm.pattern].payload.or_pat.alternatives) {
    out.emplace_back(alt, arm.body);
  }
}

// A condition pattern may itself be an or-pattern, which lower_arm_test
// rejects because it expands alternatives at the match level instead.
// Only the top level of a condition is handled; an or-pattern nested
// inside a tuple or struct pattern needs the distributive expansion
// desugaring does not yet do, and bind_pattern reports that case.
std::vector<ast::PatternIdx> Lowerer::condition_alternatives(
    ast::PatternIdx pattern) {
  if (ast.patterns[pattern].kind != ast::PatternKind::Or) {
    return {pattern};
  }
  const std::span<const ast::PatternIdx> alts =
      ast.patterns[pattern].payload.or_pat.alternatives;
  return {alts.begin(), alts.end()};
}

// Tests a condition pattern against a scrutinee place: any matching
// alternative branches to `body_block`, and only a failure of all of
// them reaches `fail_block`. lower_arm_test leaves the current block on
// the match path, so a staging block bridges it back to the next
// alternative.
void Lowerer::lower_condition_test(ast::PatternIdx pattern,
                                   Val scrut_addr,
                                   ir::TypeIdx scrut_type,
                                   ir::BlockIdx body_block,
                                   ir::BlockIdx fail_block) {
  const bool saved_borrowed = arm_borrowed_;
  arm_borrowed_ = false;
  const std::vector<ast::PatternIdx> alternatives =
      condition_alternatives(pattern);
  for (usize i = 0; i + 1 < alternatives.size() && !failed; ++i) {
    const ir::BlockIdx matched = reserve_block();
    const ir::BlockIdx next = reserve_block();
    lower_arm_test(alternatives[i], scrut_addr, scrut_type, matched, next);
    if (failed) {
      return;
    }
    emit_br(body_block);
    switch_to(next);
  }
  if (!failed) {
    lower_arm_test(alternatives.back(), scrut_addr, scrut_type, body_block,
                   fail_block);
  }
  arm_borrowed_ = saved_borrowed;
}

void Lowerer::mark_field_move(ast::ExprIdx expr) {
  if (ast.exprs[expr].kind != ast::ExprKind::Field) {
    return;
  }
  Val field = place_addr(expr);
  if (field.place && field.address && !is_copy(field.type)) {
    mark_move(field);
  }
}

Val Lowerer::lower_match(ast::ExprIdx expr, const ir::TypeIdx* expected) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprMatch& match = node.payload.get<ast::ExprMatch>();
  // A scrutinee read through a reference is a place to inspect, not a
  // value to load: the discriminant test must not move the borrow.
  const bool borrowed = scrutinee_borrowed(match.scrutinee);
  // A reference-typed scrutinee is read through as well: the pointer
  // is loaded and the arms test the value it names.
  const ir::TypeTag scrutinee_tag = tag_of(expr_type(match.scrutinee));
  const bool through_ref =
      scrutinee_tag == ir::TypeTag::Ref || scrutinee_tag == ir::TypeTag::MutRef;
  Val addr = Val{size_one, error_type(), true, false};
  if (borrowed) {
    addr = place_addr(match.scrutinee);
  } else {
    Val scrut = lower_expr(match.scrutinee, nullptr);
    if (failed || terminated_cur()) {
      return stopped_value();
    }
    addr = address_of(scrut);
    // A match consumes a non-Copy field, so the owner's drop skips it.
    mark_field_move(match.scrutinee);
  }
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  if (through_ref) {
    Val pointer = materialize(addr);
    if (failed) {
      return stopped_value();
    }
    addr = Val{pointer.op, builder.primitive(ir::TypeTag::Ptr), true, true};
  }
  ir::TypeIdx scrut_type = expr_type(match.scrutinee);
  if (through_ref) {
    scrut_type = builder.state()
                     .ref_types[builder.state().types[scrut_type].as_ref()]
                     .pointee;
  }
  // The drop walk's move event lands before the arms: an arm that
  // returns from inside never reaches the join, and without the event
  // the scrutinee's drop would run on the payload the arm took. The
  // borrow marker still lands at the join, after the arms have read
  // the payloads.
  if (!borrowed) {
    record_move_event(addr);
  }
  const ir::TypeIdx result_type = expr_type(expr);
  Val slot{size_one, result_type, false, false};
  const bool has_slot = tag_of(result_type) != ir::TypeTag::Void &&
                        tag_of(result_type) != ir::TypeTag::Error;
  if (has_slot) {
    slot = result_slot(result_type, node.span);
  }
  // Or-pattern arms expand to one test each, and a guard is copied
  // onto every alternative that shares its body.
  std::vector<ast::PatternIdx> patterns;
  std::vector<ast::ExprIdx> guards;
  std::vector<ast::ExprIdx> arm_bodies;
  patterns.reserve(match.arms.size());
  guards.reserve(match.arms.size());
  arm_bodies.reserve(match.arms.size());
  for (const ast::ExprMatchArm& arm : match.arms) {
    std::vector<std::pair<ast::PatternIdx, ast::ExprIdx>> expanded;
    expand_or_arms(arm, expanded);
    for (const auto& [pattern, body] : expanded) {
      patterns.push_back(pattern);
      guards.push_back(arm.guard);
      arm_bodies.push_back(body);
    }
  }
  std::vector<ir::BlockIdx> tests;
  std::vector<ir::BlockIdx> bodies;
  std::vector<ir::BlockIdx> guard_blocks;
  tests.reserve(patterns.size());
  bodies.reserve(patterns.size());
  guard_blocks.reserve(patterns.size());
  for (usize i = 0; i < patterns.size(); ++i) {
    tests.push_back(reserve_block());
    bodies.push_back(reserve_block());
    guard_blocks.push_back(guards[i].is_valid()
                               ? reserve_block()
                               : ir::BlockIdx(base::INVALID_IDX));
  }
  const ir::BlockIdx fail = reserve_block();
  ir::BlockIdx join = ir::BlockIdx(base::INVALID_IDX);
  if (patterns.empty()) {
    internal(node.span, "match without arms");
    return Val{size_one, error_type(), false, false};
  }
  emit_br(tests.front());
  // One epilogue per live arm; it closes the arm's path into the join.
  // The ends of the enclosing scope's values are the drop pass's to
  // place.
  std::vector<ir::BlockIdx> epilogues;
  std::vector<bool> arm_live(patterns.size(), false);
  epilogues.reserve(patterns.size());
  for (usize i = 0; i < patterns.size(); ++i) {
    epilogues.push_back(reserve_block());
  }
  const bool saved_borrowed = arm_borrowed_;
  arm_borrowed_ = borrowed || through_ref;
  // A wildcard arm ends the whole scrutinee at its own commit, so the
  // join's marker would land a second end on the same place.
  bool wildcard_commit = false;
  for (usize i = 0; i < patterns.size() && !failed; ++i) {
    // The arm's pattern bindings end at the arm's own exit, or the sweep
    // would place their drops where their slots do not dominate.
    const u32 arm_mark = static_cast<u32>(locals.size());
    switch_to(tests[i]);
    const ir::BlockIdx next = i + 1 < patterns.size() ? tests[i + 1] : fail;
    const bool has_guard = guard_blocks[i].is_valid();
    const ir::BlockIdx matched = has_guard ? guard_blocks[i] : bodies[i];
    const bool saved_guard_arm = guard_arm_;
    guard_arm_ = has_guard;
    guarded_discards_.clear();
    lower_arm_test(patterns[i], addr, scrut_type, matched, next);
    guard_arm_ = saved_guard_arm;
    if (failed) {
      return Val{size_one, error_type(), false, false};
    }
    // A guard tests after the pattern binds and falls through to the
    // next arm when it is false.
    if (has_guard) {
      switch_to(guard_blocks[i]);
      const Val guard = lower_expr(guards[i], nullptr);
      if (failed) {
        return Val{size_one, error_type(), false, false};
      }
      // A false guard falls through to the next arm, and the pattern's
      // bindings end on that edge: the next arm's test must not see
      // them. Ending them in the guard block itself would drop them on
      // the taken edge too, so the false edge gets its own block.
      const ir::BlockIdx guard_fail = reserve_block();
      emit_cond_br(use_value(guard), bodies[i], guard_fail);
      switch_to(guard_fail);
      record_end(arm_mark, node.span);
      emit_br(next);
    }
    if (!borrowed && !through_ref &&
        ast.patterns[patterns[i]].kind == ast::PatternKind::Wildcard) {
      // A wildcard discards the whole scrutinee, so the commit is where
      // its drop lands: the guard's true edge takes it, and the false
      // edge leaves the value whole for the next arm. A scrutinee the
      // match reads through a reference stays its owner's to end.
      guarded_discards_.push_back(addr);
      wildcard_commit = true;
    }
    // Arm testing always leaves lowering at the body block.
    switch_to(bodies[i]);
    // A discard a guarded arm's pattern deferred lands at the commit: the
    // guard's true edge is where the arm takes what it discards, and the
    // false edge left the value whole for the next arm.
    for (const Val& place : guarded_discards_) {
      record_drop_in_place(place.op, place.type, node.span);
    }
    guarded_discards_.clear();
    Val produced = lower_expr(arm_bodies[i], expected);
    if (failed) {
      return Val{size_one, error_type(), false, false};
    }
    if (has_slot && !terminated_cur()) {
      store_result(slot, produced);
    } else if (!has_slot) {
      mark_move(produced);
    }
    if (!terminated_cur()) {
      record_end(arm_mark, node.span);
    }
    arm_live[i] = !terminated_cur();
    if (arm_live[i]) {
      emit_br(epilogues[i]);
    }
  }
  arm_borrowed_ = saved_borrowed;
  if (failed) {
    return Val{size_one, error_type(), false, false};
  }
  for (usize i = 0; i < patterns.size(); ++i) {
    switch_to(epilogues[i]);
    if (!arm_live[i]) {
      // Nothing reaches this block; it still needs a terminator.
      emit_void(ir::Opcode::Unreachable, {});
      continue;
    }
    if (!join.is_valid()) {
      join = reserve_block();
    }
    emit_br(join);
  }
  switch_to(fail);
  emit_void(ir::Opcode::Unreachable, {});
  if (!join.is_valid()) {
    // Every arm ended the path, so the slot holds nothing and the match is
    // `!`. Reading it would emit past the `Unreachable` above.
    return Val{size_one, builder.never_type(), false, false};
  }
  switch_to(join);
  // A by-value match consumes a non-Copy scrutinee; the drop walk's
  // event was recorded before the arms, and the borrow marker lands
  // here, after the reads. A scrutinee read through a reference stays
  // its owner.
  if (!borrowed && !wildcard_commit) {
    emit_move_marker(addr, true);
  }
  if (has_slot) {
    return materialize(slot);
  }
  return Val{size_one, builder.primitive(ir::TypeTag::Void), false, false};
}

Val Lowerer::lower_if(ast::ExprIdx expr, const ir::TypeIdx* expected) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprIf& if_expr = node.payload.get<ast::ExprIf>();
  const ir::TypeIdx result_type = expr_type(expr);
  const bool has_slot = tag_of(result_type) != ir::TypeTag::Void &&
                        tag_of(result_type) != ir::TypeTag::Error;
  Val slot{size_one, result_type, false, false};
  if (has_slot) {
    slot = result_slot(result_type, node.span);
  }
  const ast::Cond& cond_node = ast.conds[if_expr.cond];
  // A `comp if` selects its arm during lowering: an unselected arm may
  // name a method the concrete specialization cannot answer, so it
  // must never reach codegen.
  if (if_expr.is_comp && !cond_node.is_pattern) {
    CompVal selected;
    if (!comp_lowering_.evaluate(module, cond_node.value, selected)) {
      return stopped_value();
    }
    if (selected.value.tag != CompValue::Tag::Bool) {
      internal(node.span, "comp condition without a value");
      return stopped_value();
    }
    const ast::BlockIdx chosen =
        selected.value.bool_value ? if_expr.then_block : if_expr.else_block;
    if (!chosen.is_valid()) {
      if (has_slot) {
        internal(node.span, "value comp if without else");
        return stopped_value();
      }
      return Val{size_one, builder.primitive(ir::TypeTag::Void), false, false};
    }
    const u32 arm_mark = static_cast<u32>(locals.size());
    Val produced = lower_block(chosen, expected);
    if (failed) {
      return Val{size_one, error_type(), false, false};
    }
    if (has_slot && !terminated_cur()) {
      store_result(slot, produced);
    } else if (!has_slot) {
      mark_move(produced);
    }
    if (!terminated_cur()) {
      record_end(arm_mark, node.span);
    }
    if (has_slot) {
      return materialize(slot);
    }
    return Val{size_one, builder.primitive(ir::TypeTag::Void), false, false};
  }
  ir::BlockIdx else_block = reserve_block();
  ir::BlockIdx join = ir::BlockIdx(base::INVALID_IDX);
  const ir::BlockIdx then_epilogue = reserve_block();
  const ir::BlockIdx else_epilogue = reserve_block();
  bool then_live = false;
  bool else_live = false;

  // Ends one arm: the result lands where it belongs and the arm's own
  // bindings end. The ends of the enclosing scope's values are the drop
  // pass's to place.
  auto arm_tail = [&](Val produced, u32 arm_mark, ir::BlockIdx epilogue,
                      bool& live_out) {
    if (has_slot && !terminated_cur()) {
      store_result(slot, produced);
    } else if (!has_slot) {
      mark_move(produced);
    }
    if (!terminated_cur()) {
      record_end(arm_mark, node.span);
    }
    live_out = !terminated_cur();
    if (live_out) {
      emit_br(epilogue);
    }
  };

  if (!cond_node.is_pattern) {
    ir::BlockIdx then_block = reserve_block();
    Val cond = lower_expr(cond_node.value, nullptr);
    if (failed) {
      return stopped_value();
    }
    if (terminated_cur()) {
      seal_blocks({then_block, else_block, then_epilogue, else_epilogue, join});
      return stopped_value();
    }
    Val material = materialize(cond);
    emit_cond_br(material.op, then_block, else_block);
    switch_to(then_block);
    {
      const u32 arm_mark = static_cast<u32>(locals.size());
      arm_tail(lower_block(if_expr.then_block, expected), arm_mark,
               then_epilogue, then_live);
    }
    if (failed) {
      return Val{size_one, error_type(), false, false};
    }
    switch_to(else_block);
    if (if_expr.else_block.is_valid()) {
      const u32 arm_mark = static_cast<u32>(locals.size());
      arm_tail(lower_block(if_expr.else_block, expected), arm_mark,
               else_epilogue, else_live);
    } else if (has_slot) {
      internal(node.span, "value if without else");
      return Val{size_one, error_type(), false, false};
    } else {
      // Statement position without else: the empty arm owns everything.
      else_live = true;
      emit_br(else_epilogue);
    }
    if (failed) {
      return Val{size_one, error_type(), false, false};
    }
  } else {
    Val init = lower_expr(cond_node.init, nullptr);
    if (failed) {
      return stopped_value();
    }
    if (terminated_cur()) {
      seal_blocks({else_block, then_epilogue, else_epilogue, join});
      return stopped_value();
    }
    Val addr = address_of(init);
    const ir::TypeIdx scrut_type = expr_type(cond_node.init);
    // The binding takes a non-Copy payload out of a field, so the
    // field's place is moved and the owner's drop skips it.
    mark_field_move(cond_node.init);
    // The condition's bindings are locals of the then-arm, so its exit
    // ends them rather than the enclosing scope.
    const u32 arm_mark = static_cast<u32>(locals.size());
    ir::BlockIdx body_block = reserve_block();
    lower_condition_test(cond_node.pattern, addr, scrut_type, body_block,
                         else_block);
    if (failed) {
      return Val{size_one, error_type(), false, false};
    }
    // The then-arm's binding takes a non-`Copy` payload out of the
    // scrutinee, so the drop walk's move event lands at the top of the
    // body: a body that returns from inside still records it. The
    // borrow marker lands at the arm's tail, after the binding is read,
    // since a terminated block takes no more instructions.
    switch_to(body_block);
    record_move_event(addr);
    auto finish_then_arm = [&](Val produced, ir::BlockIdx epilogue,
                               bool& live_out) {
      if (!terminated_cur()) {
        emit_move_marker(addr);
      }
      arm_tail(produced, arm_mark, epilogue, live_out);
    };
    finish_then_arm(lower_block(if_expr.then_block, expected), then_epilogue,
                    then_live);
    if (failed) {
      return Val{size_one, error_type(), false, false};
    }
    switch_to(else_block);
    if (if_expr.else_block.is_valid()) {
      // The condition consumes its scrutinee on either arm, so the
      // else-arm records the move too and a later read does not see it.
      auto finish_else_arm = [&](Val produced, ir::BlockIdx epilogue,
                                 bool& live_out) {
        if (!terminated_cur()) {
          // The condition consumes its scrutinee on either arm, so the
          // arm the pattern did not take ends the value in place rather
          // than moving it and leaving its destructor unrun. Ending it
          // is itself the move the borrow walk sees.
          if (may_end(addr.type)) {
            record_drop_in_place(addr.op, addr.type, node.span);
          } else {
            mark_move(addr);
          }
        }
        arm_tail(produced, arm_mark, epilogue, live_out);
      };
      finish_else_arm(lower_block(if_expr.else_block, expected), else_epilogue,
                      else_live);
      if (failed) {
        return Val{size_one, error_type(), false, false};
      }
    } else if (!has_slot) {
      else_live = true;
      emit_br(else_epilogue);
    } else {
      internal(node.span, "value if without else");
      return Val{size_one, error_type(), false, false};
    }
  }
  // A dead arm's epilogue only closes the block.
  const auto fill_epilogue = [&](ir::BlockIdx epilogue, bool here_live) {
    switch_to(epilogue);
    if (!here_live) {
      emit_void(ir::Opcode::Unreachable, {});
      return;
    }
    if (!join.is_valid()) {
      join = reserve_block();
    }
    emit_br(join);
  };
  fill_epilogue(then_epilogue, then_live);
  fill_epilogue(else_epilogue, else_live);
  if (!join.is_valid()) {
    // Both arms ended the path, so the slot holds nothing and the `if`
    // is `!`.
    return Val{size_one, builder.never_type(), false, false};
  }
  switch_to(join);
  if (has_slot) {
    return materialize(slot);
  }
  return Val{size_one, builder.primitive(ir::TypeTag::Void), false, false};
}

Val Lowerer::lower_comp_for(ast::BlockIdx block,
                            ast::ExprIdx loop_expr,
                            const ir::TypeIdx* expected) {
  const diag::Span span = ast.exprs[loop_expr].span;
  const ast::Block& desugared = ast.blocks[block];
  const ast::StmtIdx cursor_stmt = desugared.statements[0];
  const ast::StmtDecl& decl =
      ast.stmts[cursor_stmt].payload.get<ast::StmtDecl>();
  const ast::ExprIdx into = decl.init;
  if (ast.exprs[into].kind != ast::ExprKind::MethodCall) {
    internal(span, "comp for without iterator");
    return Val{size_one, error_type(), false, false};
  }
  const ast::ExprIdx head =
      ast.exprs[into].payload.get<ast::ExprMethodCall>().receiver;
  CompVal sequence;
  if (!comp_lowering_.evaluate(module, head, sequence)) {
    return Val{size_one, error_type(), false, false};
  }
  std::vector<CompValue> elements;
  if (sequence.value.tag == CompValue::Tag::Array) {
    elements = sequence.value.fields;
  } else if (sequence.value.tag == CompValue::Tag::Struct &&
             ast.exprs[head].kind == ast::ExprKind::Range &&
             sequence.value.fields.size() == 2) {
    const ast::ExprRange& range = ast.exprs[head].payload.get<ast::ExprRange>();
    if (!range.start.is_valid() || !range.end.is_valid() ||
        sequence.value.fields[0].fields.size() != 1 ||
        sequence.value.fields[1].fields.size() != 1) {
      internal(span, "comp for range without bounds");
      return Val{size_one, error_type(), false, false};
    }
    const u64 first = sequence.value.fields[0].fields[0].int_value;
    const u64 last = sequence.value.fields[1].fields[0].int_value;
    for (u64 value = first; range.inclusive ? value <= last : value < last;
         ++value) {
      CompValue item;
      item.tag = CompValue::Tag::Int;
      item.int_value = value;
      elements.push_back(std::move(item));
    }
  } else {
    internal(span, "comp for head without sequence");
    return Val{size_one, error_type(), false, false};
  }
  const ast::ExprLoop& loop = ast.exprs[loop_expr].payload.get<ast::ExprLoop>();
  const ast::ExprIdx match_expr = ast.blocks[loop.body].value;
  const ast::ExprMatch& match =
      ast.exprs[match_expr].payload.get<ast::ExprMatch>();
  const ast::PatternIdx wrapper = match.arms[0].pattern;
  const ast::PatternIdx element =
      ast.patterns[wrapper].payload.tuple.elements[0];
  ir::TypeIdx element_type = builder.primitive(ir::TypeTag::Void);
  if (tag_of(sequence.type) == ir::TypeTag::Array) {
    element_type =
        builder.array_types()[builder.types()[sequence.type].as_array()]
            .element;
  }
  for (const CompValue& item : elements) {
    CompScope scope;
    scope.frames.emplace_back();
    if (!comp_lowering_.bind_pattern(
            module, element, CompVal{item, element_type}, scope, span)) {
      return Val{size_one, error_type(), false, false};
    }
    const usize mark = comp_scope_.size();
    for (auto& binding : scope.frames.back()) {
      comp_scope_.push_back(std::move(binding));
    }
    Val produced = lower_expr(match.arms[0].body, expected);
    comp_scope_.resize(mark);
    if (failed || terminated_cur()) {
      return produced;
    }
  }
  return Val{size_one, builder.primitive(ir::TypeTag::Void), false, false};
}

Val Lowerer::lower_loop(ast::ExprIdx expr) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprLoop& loop_expr = node.payload.get<ast::ExprLoop>();
  ir::BlockIdx header = reserve_block();
  ir::BlockIdx exit = reserve_block();
  emit_br(header);
  switch_to(header);
  const u32 drops = static_cast<u32>(locals.size());
  break_targets_.push_back({exit, drops});
  continue_targets_.push_back({header, drops});
  lower_block(loop_expr.body, nullptr);
  if (failed) {
    return Val{size_one, error_type(), false, false};
  }
  if (!terminated_cur()) {
    emit_br(header);
  }
  break_targets_.pop_back();
  continue_targets_.pop_back();
  switch_to(exit);
  // A loop with no `break` reaches no exit: the block is dead and the
  // loop's value is `!`, so the caller does not fall through it.
  if (tag_of(expr_type(expr)) == ir::TypeTag::Never) {
    emit_void(ir::Opcode::Unreachable, {});
    return Val{size_one, builder.never_type(), false, false};
  }
  return Val{size_one, builder.primitive(ir::TypeTag::Void), false, false};
}

Val Lowerer::lower_while(ast::ExprIdx expr) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprWhile& while_expr = node.payload.get<ast::ExprWhile>();
  ir::BlockIdx header = reserve_block();
  ir::BlockIdx body = reserve_block();
  ir::BlockIdx exit = reserve_block();
  emit_br(header);
  switch_to(header);
  const ast::Cond& cond_node = ast.conds[while_expr.cond];
  // The condition's bindings live for one iteration, so the mark is
  // taken before the test pushes them: the body's exit and a `break` or
  // `continue` all end them.
  const u32 drops = static_cast<u32>(locals.size());
  if (!cond_node.is_pattern) {
    Val cond = lower_expr(cond_node.value, nullptr);
    if (failed) {
      return stopped_value();
    }
    if (terminated_cur()) {
      seal_blocks({body, exit});
      return stopped_value();
    }
    emit_cond_br(materialize(cond).op, body, exit);
    switch_to(body);
  } else {
    // The scrutinee re-evaluates on every iteration; the header both
    // tests and binds, so continue re-enters the test.
    Val init = lower_expr(cond_node.init, nullptr);
    if (failed) {
      return stopped_value();
    }
    if (terminated_cur()) {
      seal_blocks({body, exit});
      return stopped_value();
    }
    Val addr = address_of(init);
    const ir::TypeIdx scrut_type = expr_type(cond_node.init);
    mark_field_move(cond_node.init);
    lower_condition_test(cond_node.pattern, addr, scrut_type, body, exit);
    if (failed) {
      return Val{size_one, error_type(), false, false};
    }
    // lower_condition_test leaves the current block on the match path,
    // which is the loop body. The move lands after the test bound the
    // payload, and before the body, so neither is use-after-move.
    mark_move(addr);
  }
  break_targets_.push_back({exit, drops});
  continue_targets_.push_back({header, drops});
  lower_block(while_expr.body, nullptr);
  if (failed) {
    return Val{size_one, error_type(), false, false};
  }
  if (!terminated_cur()) {
    record_end(drops, node.span);
  }
  if (!terminated_cur()) {
    emit_br(header);
  }
  break_targets_.pop_back();
  continue_targets_.pop_back();
  switch_to(exit);
  return Val{size_one, builder.primitive(ir::TypeTag::Void), false, false};
}

// `?` on an enum: the first variant yields its first payload, any
// other variant returns the scrutinee unchanged. Checking guarantees
// the scrutinee and the enclosing return type are the same enum.
Val Lowerer::lower_question(ast::ExprIdx expr) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprQuestion& question = node.payload.get<ast::ExprQuestion>();
  Val scrut = lower_expr(question.inner, nullptr);
  if (failed || terminated_cur()) {
    return stopped_value();
  }
  Val addr = address_of(scrut);
  const ir::TypeIdx scrut_type = expr_type(question.inner);
  mark_field_move(question.inner);
  const std::vector<ir::TypeIdx> first = variant_payload(scrut_type, 0);
  if (first.empty()) {
    internal(node.span, "question without a success variant");
    return Val{size_one, error_type(), false, false};
  }
  const Val tag = load_disc(addr);
  const ir::TypeIdx boolean = builder.primitive(ir::TypeTag::I1);
  const ir::BlockIdx ok_block = reserve_block();
  const ir::BlockIdx err_block = reserve_block();
  const ir::BlockIdx join_block = reserve_block();
  const ir::RegisterIdx test =
      emit(ir::Opcode::Eq, boolean, {tag.op, disc_operand(0)});
  emit_cond_br(to_operand(test, boolean), ok_block, err_block);
  // Propagating keeps the original value, so the payload slot still
  // holds a valid scrutinee to return by value. The copy is what the
  // caller owns now, so the move is marked before the exit ends the
  // other live values.
  switch_to(err_block);
  const ir::OperandIdx propagate = use_value(addr);
  // Leaving the function ends every live value on this path; the
  // success path continues at ok_block and the pass places its ends
  // separately.
  record_end(0, node.span);
  emit_void(ir::Opcode::Ret, {propagate});
  switch_to(ok_block);
  const Val payload = load_payload_field(addr, scrut_type, 0, 0);
  emit_br(join_block);
  // Both arms read the discriminant and payload out of this place, so
  // the move lands at the join; placing it earlier would report those
  // very reads as use-after-move.
  switch_to(join_block);
  mark_move(addr);
  return payload;
}

bool Lowerer::report_nesting(diag::Span span) {
  if (reported_too_deep_) {
    return true;
  }
  reported_too_deep_ = true;
  const u32 index = bag.emit<i18n::Key::LowerNestingTooDeep>(
      DiagCode::TooDeep, span, nesting_.limit());
  (void)index;
  return true;
}

// A dynamic array index names no place the drop walk can track. A
// value with a destructor cannot leave through one: the array's glue
// would still end every element.
bool Lowerer::reads_through_array_element(ast::ExprIdx expr) {
  const ast::ExprNode& node = ast.exprs[expr];
  switch (node.kind) {
    case ast::ExprKind::Index: {
      const ast::ExprIndex& index = node.payload.get<ast::ExprIndex>();
      const ir::TypeIdx receiver = expr_type(index.receiver);
      if (receiver.is_valid() && tag_of(receiver) == ir::TypeTag::Array) {
        return true;
      }
      return reads_through_array_element(index.receiver);
    }
    case ast::ExprKind::Field:
      return reads_through_array_element(
          node.payload.get<ast::ExprField>().receiver);
    default: return false;
  }
}

Val Lowerer::lower_moved(ast::ExprIdx expr, const ir::TypeIdx* expected) {
  const ir::TypeIdx moved = expr_type(expr);
  if (moved.is_valid() && runs_destructor(moved) &&
      reads_through_array_element(expr)) {
    const ast::ExprKind kind = ast.exprs[expr].kind;
    if ((kind == ast::ExprKind::Field || kind == ast::ExprKind::Index) &&
        is_rooted_place(expr)) {
      Val place = place_addr(expr);
      if (failed) {
        return place;
      }
      const ir::Operand& operand = builder.state().operands[place.op.idx];
      u32 local_index = 0;
      std::vector<u32> path;
      if (operand.is<ir::RegisterIdx>() &&
          place_of_register(operand.as_register().idx, local_index, path)) {
        return place;
      }
    } else if (!is_rooted_place(expr)) {
      // A temporary is registered with the drop walk by the index
      // lowering, which also rejects a dynamic element there.
      return lower_expr(expr, expected);
    }
    const u32 index = bag.emit<i18n::Key::LowerMoveOutOfElement>(
        DiagCode::MoveOutOfElement, ast.exprs[expr].span);
    (void)index;
    // The refused move hands back an error type, which no projection can
    // index into; without the flag the binding lowered from it reports a
    // missing field on top of the refusal.
    failed = true;
    return Val{size_one, error_type(), false, false};
  }
  // Only a rooted projection names storage: the field of a call's
  // result is a temporary, and reading it is what it always was.
  if (ast.exprs[expr].kind != ast::ExprKind::Field || !is_rooted_place(expr)) {
    return lower_expr(expr, expected);
  }
  // A reference field is a handle the region rules govern: it is still
  // loaded, because moving one out of its owner is the conflict those
  // rules read. An owned field is handed over as a place, so the drop
  // walk records the partial move.
  if (moved.is_valid() && ir::is_pointer_type(tag_of(moved))) {
    return lower_expr(expr, expected);
  }
  return place_addr(expr);
}

// The `asm(...)` expression. The checker settled the operands' shapes
// and types; here the template meets the arch, and what the checker
// could not know becomes a diagnostic.
Val Lowerer::lower_asm(ast::ExprIdx expr) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprAsm& a = node.payload.get<ast::ExprAsm>();
  const diag::Span span = node.span;

  const bool arch_ok =
      arch == "x86_64" || arch == "riscv64" || arch == "aarch64";
  if (!arch_ok) {
    const u32 index = bag.emit<i18n::Key::LowerAsmTargetUnsupported>(
        DiagCode::Unsupported, span, arch);
    (void)index;
    failed = true;
    return Val{size_one, error_type(), false, false};
  }
  const u8 arch_bit = arch == "x86_64"    ? ir::ASM_ARCH_X86_64
                      : arch == "aarch64" ? ir::ASM_ARCH_AARCH64
                                          : ir::ASM_ARCH_RISCV64;

  const std::string templ = text::unescape_string(a.templ);
  // A straight-line template only: no labels, no branches, no returns.
  {
    usize at = 0;
    while (true) {
      const usize eol = templ.find('\n', at);
      const std::string_view raw = std::string_view(templ).substr(
          at,
          eol == std::string_view::npos ? std::string_view::npos : eol - at);
      std::string_view line = raw;
      if (const usize hash = line.find('#'); hash != std::string_view::npos) {
        line = line.substr(0, hash);
      }
      const auto space = [](char c) {
        return c == ' ' || c == '\t' || c == '\r';
      };
      while (!line.empty() && space(line.front())) {
        line.remove_prefix(1);
      }
      while (!line.empty() && space(line.back())) {
        line.remove_suffix(1);
      }
      if (!line.empty()) {
        bool bad = false;
        if (line.front() == '.') {
          bad = true;
        } else {
          const usize at_space = line.find_first_of(" \t");
          const std::string_view mnemonic = line.substr(0, at_space);
          if (mnemonic.back() == ':') {
            bad = true;
          } else if (asm_is_control_flow(mnemonic, arch)) {
            bad = true;
          }
        }
        if (bad) {
          const u32 index = bag.emit<i18n::Key::LowerAsmNotStraightLine>(
              DiagCode::Unsupported, span, line);
          (void)index;
          failed = true;
          return Val{size_one, error_type(), false, false};
        }
      }
      if (eol == std::string_view::npos) {
        break;
      }
      at = eol + 1;
    }
  }

  // The register the frame lives on is off limits: the stack pointer is
  // always reserved, and each backend's frame pointer with it.
  const std::string_view target_arch = arch;
  const std::string_view frame_base = target_arch == "x86_64"    ? "rbp"
                                      : target_arch == "aarch64" ? "x29"
                                                                 : "s1";
  const auto is_reserved = [target_arch,
                            frame_base](std::string_view name) -> bool {
    if (target_arch == "x86_64") {
      return name == "rsp" || name == frame_base;
    }
    if (target_arch == "aarch64") {
      // sp/x31 and fp/x29 anchor the frame; x21 and x22 are pinned by
      // the entry wrapper for argc and argv, which the runtime reads;
      // x28 carries the indirect-result pointer across the body.
      return name == "sp" || name == "x31" || name == frame_base ||
             name == "x21" || name == "x22" || name == "x28";
    }
    // sp/x2 and s1/x9 anchor the frame; tp/x4 and s5/x21 are pinned by
    // the entry wrapper for argv and argc, which the runtime reads.
    return name == "sp" || name == "x2" || name == frame_base || name == "x9" ||
           name == "tp" || name == "x4" || name == "s5" || name == "x21";
  };
  const auto reject_reserved = [this, is_reserved](std::string_view name,
                                                   diag::Span span) {
    if (!is_reserved(name)) {
      return false;
    }
    const u32 index = bag.emit<i18n::Key::LowerAsmReservedRegister>(
        DiagCode::Unsupported, span, name);
    (void)index;
    return true;
  };

  std::vector<ir::InlineAsmOperand> rows;
  std::vector<ir::OperandIdx> values;
  for (const ast::AsmOperand& operand : a.operands) {
    const ir::AsmRegister* known =
        ir::find_asm_register_for(operand.reg, arch_bit);
    if (known == nullptr) {
      const u32 index = bag.emit<i18n::Key::LowerAsmRegisterOnTarget>(
          DiagCode::Unsupported, operand.span, operand.reg, arch);
      (void)index;
      failed = true;
      return Val{size_one, error_type(), false, false};
    }
    if (reject_reserved(operand.reg, operand.span)) {
      failed = true;
      return Val{size_one, error_type(), false, false};
    }
    rows.push_back(ir::InlineAsmOperand{
        .kind = operand.kind == ast::AsmOperandKind::In
                    ? ir::InlineAsmOperandKind::In
                : operand.kind == ast::AsmOperandKind::Out
                    ? ir::InlineAsmOperandKind::Out
                    : ir::InlineAsmOperandKind::InOut,
        .reg = intern_copied(operand.reg),
    });
    if (operand.kind == ast::AsmOperandKind::Out) {
      continue;
    }
    // An operand is a value, never a place: a variable reads as its
    // bytes, not its slot.
    const Val value = materialize(lower_expr(operand.value, nullptr));
    if (failed) {
      return Val{size_one, error_type(), false, false};
    }
    values.push_back(value.op);
  }

  std::vector<ir::InlineAsmClobber> clobbers;
  for (const ast::Ident& clobber : a.clobbers) {
    const std::string_view name = clobber.name;
    if (name != "memory") {
      const ir::AsmRegister* known = ir::find_asm_register_for(name, arch_bit);
      if (known == nullptr) {
        const u32 index = bag.emit<i18n::Key::LowerAsmRegisterOnTarget>(
            DiagCode::Unsupported, clobber.span, name, arch);
        (void)index;
        failed = true;
        return Val{size_one, error_type(), false, false};
      }
      if (reject_reserved(name, clobber.span)) {
        failed = true;
        return Val{size_one, error_type(), false, false};
      }
    }
    clobbers.push_back(ir::InlineAsmClobber{intern_copied(name)});
  }

  const u32 operands_head =
      static_cast<u32>(builder.state().inline_asm_operands.size());
  for (const ir::InlineAsmOperand& row : rows) {
    builder.inline_asm_operand(row);
  }
  const u32 clobbers_head =
      static_cast<u32>(builder.state().inline_asm_clobbers.size());
  for (const ir::InlineAsmClobber& clobber : clobbers) {
    builder.inline_asm_clobber(clobber);
  }
  const str::StringPoolId templ_id = intern_copied(templ);
  const ir::InlineAsmIdx asm_idx = builder.inline_asm(ir::InlineAsm{
      .templ = templ_id,
      .operands =
          ir::InlineAsmOperandIdxRange(ir::InlineAsmOperandIdx(operands_head),
                                       static_cast<u32>(rows.size())),
      .clobbers =
          ir::InlineAsmClobberIdxRange(ir::InlineAsmClobberIdx(clobbers_head),
                                       static_cast<u32>(clobbers.size())),
  });

  std::vector<ir::OperandIdx> ops;
  ops.reserve(values.size() + 1);
  ops.push_back(builder.operand(ir::Operand::from_inline_asm(
      asm_idx, builder.primitive(ir::TypeTag::Void))));
  for (const ir::OperandIdx value : values) {
    ops.push_back(value);
  }

  const ir::TypeIdx result = expr_type(expr);
  if (tag_of(result) == ir::TypeTag::Void) {
    emit_void(ir::Opcode::InlineAsm, ops);
    return Val{size_one, result, false, false};
  }
  const ir::RegisterIdx dst = emit(ir::Opcode::InlineAsm, result, ops);
  return Val{to_operand(dst, result), result, false, false};
}

Val Lowerer::lower_expr(ast::ExprIdx expr, const ir::TypeIdx* expected) {
  if (failed) {
    return Val{size_one, error_type(), false, false};
  }
  // Every expression routes through here, so this one check bounds the
  // whole walk.
  if (nesting_.exhausted()) {
    report_nesting(ast.exprs[expr].span);
    failed = true;
    return Val{size_one, error_type(), false, false};
  }
  const base::NestingScope scope(nesting_);
  const ast::ExprNode& node = ast.exprs[expr];
  SpanGuard guard{this, cur_span_};
  cur_span_ = node.span;
  switch (node.kind) {
    case ast::ExprKind::Literal: {
      const ast::ExprLiteral& literal = node.payload.get<ast::ExprLiteral>();
      // The checker already settled this literal's type; re-deriving it
      // would emit an `i32` in a `usize` function, which is invalid IR.
      const ir::TypeIdx checked = expr_type(expr);
      const ir::TypeIdx* hint = expected;
      if (tag_of(checked) != ir::TypeTag::Error) {
        hint = &checked;
      }
      return lower_literal(literal.value, hint);
    }
    case ast::ExprKind::Asm: {
      return lower_asm(expr);
    }
    case ast::ExprKind::Path: {
      return lower_path(expr, expected);
    }
    case ast::ExprKind::Struct: {
      return lower_struct(expr);
    }
    case ast::ExprKind::Tuple: {
      return lower_tuple(expr);
    }
    case ast::ExprKind::Array: {
      return lower_array(expr);
    }
    case ast::ExprKind::Unary: {
      const ast::ExprUnary& unary = node.payload.get<ast::ExprUnary>();
      if (const analyzer::CheckedModule::CallTarget* target = call_target(expr);
          target != nullptr) {
        return lower_spec_unary(expr, target);
      }
      // A `-` before a literal is the literal's own sign: `-128i8` is a
      // value, not a subtraction, so a checked build never sees an
      // overflow where the source wrote one.
      if (unary.op == ast::UnaryOp::Neg &&
          ast.exprs[unary.inner].kind == ast::ExprKind::Literal) {
        const ast::ExprLiteral& literal =
            ast.exprs[unary.inner].payload.get<ast::ExprLiteral>();
        const ir::TypeIdx checked = expr_type(expr);
        const ir::TypeIdx* hint = expected;
        if (tag_of(checked) != ir::TypeTag::Error) {
          hint = &checked;
        }
        return lower_literal(literal.value, hint, /*negate=*/true);
      }
      Val inner = lower_moved(unary.inner, nullptr);
      if (failed || terminated_cur()) {
        return stopped_value();
      }
      const ir::TypeTag tag = tag_of(inner.type);
      if (unary.op == ast::UnaryOp::Not) {
        const ir::RegisterIdx dst =
            emit(ir::Opcode::Not, inner.type, {use_value(inner)});
        return Val{to_operand(dst, inner.type), inner.type, false, false};
      }
      if (unary.op == ast::UnaryOp::BitNot) {
        const ir::RegisterIdx dst =
            emit(ir::Opcode::Not, inner.type, {use_value(inner)});
        return Val{to_operand(dst, inner.type), inner.type, false, false};
      }
      // A float's negation is its sign bit flipped; `0.0 - x` answers
      // `+0.0` for `+0.0`, where the source asks for `-0.0`.
      if (tag == ir::TypeTag::F32 || tag == ir::TypeTag::F64) {
        const ir::RegisterIdx dst =
            emit(ir::Opcode::FNeg, inner.type, {use_value(inner)});
        return Val{to_operand(dst, inner.type), inner.type, false, false};
      }
      Val zero = lower_literal_zero(inner.type, node.span);
      if (failed || terminated_cur()) {
        return stopped_value();
      }
      const ir::RegisterIdx dst =
          emit(ir::Opcode::IntSub, inner.type, {zero.op, use_value(inner)});
      return Val{to_operand(dst, inner.type), inner.type, false, false};
    }
    case ast::ExprKind::Borrow: {
      const ast::ExprBorrow& borrow = node.payload.get<ast::ExprBorrow>();
      record_borrow_of(borrow.inner);
      if (ast.exprs[borrow.inner].kind == ast::ExprKind::Index) {
        const ast::ExprIndex& index =
            ast.exprs[borrow.inner].payload.get<ast::ExprIndex>();
        if (is_range_type(expr_type(index.index))) {
          Val base = lower_expr(index.receiver, nullptr);
          if (failed || terminated_cur()) {
            return stopped_value();
          }
          Val position = lower_expr(index.index, nullptr);
          if (failed || terminated_cur()) {
            return stopped_value();
          }
          return lower_subslice(base, position, borrow.is_mut, node.span);
        }
      }
      Val place = place_addr(borrow.inner);
      if (failed || terminated_cur()) {
        return stopped_value();
      }
      const ir::TypeIdx ref = builder.reference_type(place.type, borrow.is_mut);
      const ir::RegisterIdx loan = emit(ir::Opcode::Borrow, ref, {place.op});
      return Val{to_operand(loan, ref), ref, false, false};
    }
    case ast::ExprKind::Binary: {
      return lower_binary(expr);
    }
    case ast::ExprKind::Cast: {
      const ast::ExprCast& cast = node.payload.get<ast::ExprCast>();
      Val inner = lower_expr(cast.inner, nullptr);
      if (failed || terminated_cur()) {
        return stopped_value();
      }
      const ir::TypeIdx target = expr_type(expr);
      if (tag_of(target) == ir::TypeTag::Error) {
        internal(node.span, "cast without type");
        return Val{size_one, error_type(), false, false};
      }
      // A cast of a reference reads the borrow instead of consuming it:
      // the reference answers for its place after the cast as before,
      // and the pointer the cast yields is outside the region system.
      // A value of any other type - an owning one first - the cast
      // consumes the way any use of it does.
      const bool borrows = tag_of(inner.type) == ir::TypeTag::Ref ||
                           tag_of(inner.type) == ir::TypeTag::MutRef;
      const ir::RegisterIdx dst =
          emit(ir::Opcode::TypeCast, target,
               {borrows ? read_borrow(inner) : use_value(inner)});
      return Val{to_operand(dst, target), target, false, false};
    }
    case ast::ExprKind::Call: {
      return lower_call(expr);
    }
    case ast::ExprKind::MethodCall: {
      return lower_method_call(expr);
    }
    case ast::ExprKind::Field: {
      const ast::ExprField& field = node.payload.get<ast::ExprField>();
      // A rooted receiver is projected where it lives: reading a field
      // out of a copy would copy the whole value, and a field of a
      // borrowed place would look like a move out of the borrow.
      const bool rooted = is_rooted_place(field.receiver);
      Val base = rooted ? place_addr(field.receiver)
                        : lower_expr(field.receiver, nullptr);
      if (failed || terminated_cur()) {
        return stopped_value();
      }
      // A field read out of a value that stands in no place reads out of
      // the aggregate the temporary holds. The temporary takes a slot of
      // this frame and ends at the enclosing block, so the fields the
      // read leaves behind are ended there and the one it hands on is a
      // move from the aggregate.
      bool temporary = false;
      if (!rooted && may_end(base.type)) {
        if (!base.address) {
          base = address_of(base);
          if (failed) {
            return stopped_value();
          }
        }
        const ir::Operand& operand = builder.state().operands[base.op.idx];
        u32 tracked = 0;
        std::vector<u32> tracked_path;
        if (operand.is<ir::RegisterIdx>() &&
            !place_of_register(operand.as_register().idx, tracked,
                               tracked_path)) {
          locals.emplace_back(std::string_view(), operand.as_register(),
                              base.type);
          record_event(OwnershipEvent::Kind::Bind,
                       static_cast<u32>(locals.size() - 1), {}, node.span);
          temporary = true;
        }
      }
      Val projected = field_addr(base, field.name.name, node.span);
      if (temporary) {
        // The read hands the field on, so it leaves the aggregate: the
        // address is what places the move, and the value the expression
        // returns is a load that names no storage of its own. The walk
        // records the move where the field sits, the way a bind out of
        // a local records it, and emits no marker for a place.
        projected.place = true;
        record_move_event(projected);
      }
      return materialize(projected);
    }
    case ast::ExprKind::Deref: {
      return materialize(place_addr(expr));
    }
    case ast::ExprKind::Question: {
      return lower_question(expr);
    }
    case ast::ExprKind::If: {
      return lower_if(expr, expected);
    }
    case ast::ExprKind::Match: {
      return lower_match(expr, expected);
    }
    case ast::ExprKind::Loop: {
      return lower_loop(expr);
    }
    case ast::ExprKind::While: {
      return lower_while(expr);
    }
    case ast::ExprKind::Break: {
      if (break_targets_.empty()) {
        internal(node.span, "break without loop");
        return Val{size_one, error_type(), false, false};
      }
      // The body's own drop point is skipped by the branch out of it,
      // so everything the body declared ends here. The branch usually
      // sits in a nested block, so the innermost block's mark would
      // miss the body's own values.
      record_end(break_targets_.back().drops, node.span);
      emit_br(break_targets_.back().block);
      return Val{size_one, builder.never_type(), false, false};
    }
    case ast::ExprKind::Continue: {
      if (continue_targets_.empty()) {
        internal(node.span, "continue without loop");
        return Val{size_one, error_type(), false, false};
      }
      // Leaving the body early skips its normal drop point, so the
      // values the body declared are ended here instead; the mark is
      // the body's, not the nested block's the branch sits in.
      record_end(continue_targets_.back().drops, node.span);
      emit_br(continue_targets_.back().block);
      return Val{size_one, builder.never_type(), false, false};
    }
    case ast::ExprKind::Index: {
      const ast::ExprIndex& index = node.payload.get<ast::ExprIndex>();
      // A variadic slot selection resolves during specialization: the
      // comp-known index picks the runtime parameter bound to that slot.
      const ir::TypeIdx selected = expr_type(expr);
      if (!variadic_slots_.empty() && tag_of(selected) == ir::TypeTag::Tuple) {
        const ir::TupleType& shape =
            builder.tuple_types()[builder.types()[selected].as_tuple()];
        if (shape.elements.size() == 1 &&
            tag_of(shape.elements[0]) == ir::TypeTag::Error) {
          CompVal position;
          if (!comp_lowering_.evaluate(module, index.index, position)) {
            return stopped_value();
          }
          if (position.value.tag != CompValue::Tag::Int ||
              position.value.int_value >= variadic_slots_.size()) {
            internal(node.span, "variadic slot out of range");
            return stopped_value();
          }
          return variadic_slots_[static_cast<usize>(position.value.int_value)];
        }
      }
      if (const analyzer::CheckedModule::CallTarget* target = call_target(expr);
          target != nullptr) {
        return lower_spec_index(expr, target, false);
      }
      if (is_range_type(expr_type(index.index))) {
        Val base = lower_expr(index.receiver, nullptr);
        if (failed || terminated_cur()) {
          return stopped_value();
        }
        Val position = lower_expr(index.index, nullptr);
        if (failed || terminated_cur()) {
          return stopped_value();
        }
        return lower_subslice(base, position, false, node.span);
      }
      Val base = lower_expr(index.receiver, nullptr);
      if (failed || terminated_cur()) {
        return stopped_value();
      }
      if (!base.address) {
        base = address_of(base);
      }
      const bool temporary = !is_rooted_place(index.receiver) &&
                             tag_of(base.type) == ir::TypeTag::Array &&
                             may_end(base.type);
      if (temporary) {
        const ir::Operand& operand = builder.state().operands[base.op.idx];
        u32 tracked = 0;
        std::vector<u32> tracked_path;
        if (operand.is<ir::RegisterIdx>() &&
            !place_of_register(operand.as_register().idx, tracked,
                               tracked_path)) {
          locals.emplace_back(std::string_view(), operand.as_register(),
                              base.type);
          record_event(OwnershipEvent::Kind::Bind,
                       static_cast<u32>(locals.size() - 1), {}, node.span);
        }
      }
      Val position = lower_expr(index.index, nullptr);
      if (failed || terminated_cur()) {
        return stopped_value();
      }
      Val addr = checked_index_addr(base, position, node.span);
      if (failed) {
        return Val{size_one, error_type(), false, false};
      }
      if (temporary) {
        const ir::Operand& operand = builder.state().operands[addr.op.idx];
        u32 tracked = 0;
        std::vector<u32> tracked_path;
        if (!operand.is<ir::RegisterIdx>() ||
            !place_of_register(operand.as_register().idx, tracked,
                               tracked_path)) {
          const u32 error = bag.emit<i18n::Key::LowerMoveOutOfElement>(
              DiagCode::MoveOutOfElement, node.span);
          (void)error;
          failed = true;
          return Val{size_one, error_type(), false, false};
        }
        addr.place = true;
        record_move_event(addr);
      }
      return materialize(addr);
    }
    case ast::ExprKind::Range: return lower_range(expr);
    case ast::ExprKind::Closure: return lower_closure(expr);
    case ast::ExprKind::Block: {
      const ast::ExprBlock& block = node.payload.get<ast::ExprBlock>();
      if (!block.is_comp) {
        return lower_block(block.block, expected);
      }
      CompVal evaluated;
      if (!comp_lowering_.evaluate(module, expr, evaluated)) {
        return Val{size_one, error_type(), false, false};
      }
      return comp_lowering_.materialize(evaluated, node.span);
    }
    case ast::ExprKind::Return: {
      const ast::ExprReturn& ret = node.payload.get<ast::ExprReturn>();
      // Leaving the function ends every value still alive, so nothing
      // the caller receives outlives a value it was borrowed from. The
      // result is taken first, which moves it out of its origin.
      ir::OperandIdx result(base::INVALID_IDX);
      bool carries_result = false;
      if (ret.value.is_valid()) {
        Val value = lower_moved(ret.value, nullptr);
        if (failed || terminated_cur()) {
          return stopped_value();
        }
        // The frame ends with the return, so a view the result kept of
        // one of its locals would reach a slot that has ended.
        if (kept_view_escapes(ret.value, node.span, 0)) {
          failed = true;
          return stopped_value();
        }
        if (tag_of(value.type) != ir::TypeTag::Void) {
          result = use_value(value);
          carries_result = true;
        }
      }
      record_end(0, node.span);
      if (carries_result) {
        emit_void(ir::Opcode::Ret, {result});
      } else {
        emit_void(ir::Opcode::Ret, {});
      }
      return Val{size_one, builder.never_type(), false, false};
    }
  }
}

Val Lowerer::lower_literal_zero(ir::TypeIdx type, diag::Span span) {
  const ir::TypeTag tag = tag_of(type);
  ir::Immutable imm{.type = type, .data = {}};
  switch (tag) {
    case ir::TypeTag::F32: imm.data.f32_value = 0; break;
    case ir::TypeTag::F64: imm.data.f64_value = 0; break;
    case ir::TypeTag::I1: imm.data.i1_value = false; break;
    case ir::TypeTag::I8: imm.data.i8_value = 0; break;
    case ir::TypeTag::I16: imm.data.i16_value = 0; break;
    case ir::TypeTag::I32: imm.data.i32_value = 0; break;
    case ir::TypeTag::I64: imm.data.i64_value = 0; break;
    case ir::TypeTag::U8: imm.data.u8_value = 0; break;
    case ir::TypeTag::U16: imm.data.u16_value = 0; break;
    case ir::TypeTag::U32: imm.data.u32_value = 0; break;
    case ir::TypeTag::U64: imm.data.u64_value = 0; break;
    default:
      internal(span, "zero without numeric type");
      return Val{size_one, error_type(), false, false};
  }
  return Val{to_operand(builder.immutable(imm), type), type, false, false};
}

void Lowerer::lower_stmt(ast::StmtIdx stmt) {
  if (failed || terminated_cur()) {
    return;
  }
  const ast::StmtNode& node = ast.stmts[stmt];
  SpanGuard guard{this, cur_span_};
  cur_span_ = node.span;
  switch (node.kind) {
    case ast::StmtKind::Decl: {
      const ast::StmtDecl& decl = node.payload.get<ast::StmtDecl>();
      if (decl.is_const) {
        CompVal evaluated;
        if (!comp_lowering_.evaluate(module, decl.init, evaluated)) {
          return;
        }
        // Comp bindings never take runtime addresses: runtime reads
        // splice constants through comp_scope_, so only publish the
        // value for later comp evaluation here.
        CompScope scope;
        scope.frames.emplace_back();
        if (!comp_lowering_.bind_pattern(module, decl.pattern, evaluated, scope,
                                         node.span)) {
          return;
        }
        for (auto& binding : scope.frames.back()) {
          comp_scope_.push_back(std::move(binding));
        }
        return;
      }
      // Moving into the binding consumes a field rather than loading a
      // copy: the owner's drop walk has to see the partial move.
      const usize sources_before = borrow_sources.size();
      Val init = lower_moved(decl.init, nullptr);
      if (failed || terminated_cur()) {
        return;
      }
      // A destructuring binding takes the value apart, which a declared
      // destructor forbids. The destructor's own body is exempt.
      const ast::PatternKind bound_kind = ast.patterns[decl.pattern].kind;
      if ((bound_kind == ast::PatternKind::Struct ||
           bound_kind == ast::PatternKind::Tuple) &&
          init.place && destructure_refused(init.type, init.op, node.span)) {
        return;
      }
      if (ast.patterns[decl.pattern].kind == ast::PatternKind::Wildcard &&
          may_end(init.type)) {
        // Discarding ends the value where it stands: the place is
        // consumed first, so a later use is refused and the owner does
        // not end it again, and the pass runs the glue over the slot
        // the value lands in.
        mark_move(init);
        Val slot = init.address ? init : address_of(init);
        if (failed) {
          return;
        }
        record_drop_in_place(slot.op, init.type, node.span);
        return;
      }
      // Moving into the binding consumes a non-Copy place.
      record_place_alias(decl.init);
      const usize bound_from = locals.size();
      if (decl.for_cursor && ast.exprs[decl.init].kind == ast::ExprKind::Path) {
        const auto& init_path =
            ast.exprs[decl.init].payload.get<ast::ExprPath>();
        const auto& segments = ast.paths[init_path.idx].segments;
        if (segments.size() == 1) {
          if (const Local* source = lookup_local(segments[0].name)) {
            const ast::PatternNode& pattern = ast.patterns[decl.pattern];
            std::string_view name;
            if (pattern.kind == ast::PatternKind::Ident) {
              name = pattern.payload.ident.name.name;
            } else if (pattern.kind == ast::PatternKind::MutIdent) {
              name = pattern.payload.mut_ident.name.name;
            }
            if (!name.empty()) {
              locals.emplace_back(name, source->addr, source->type);
              return;
            }
          }
        }
      }
      const ir::OperandIdx moved = use_value(init);
      bind_pattern(decl.pattern, Val{moved, init.type, false, false});
      note_referents(init.type, bound_from, sources_before);
      return;
    }
    case ast::StmtKind::Reassign: {
      const ast::StmtReassign& reassign = node.payload.get<ast::StmtReassign>();
      // The value is read before the place is taken: `v[i] = v[j] + 1`
      // reads through a shared borrow before the place asks for the
      // exclusive one, so the two do not overlap.
      const usize sources_before = borrow_sources.size();
      Val value = lower_moved(reassign.value, nullptr);
      if (failed || terminated_cur()) {
        return;
      }
      record_place_alias(reassign.value);
      const std::span<const u32> sources(
          borrow_sources.data() + sources_before,
          borrow_sources.size() - sources_before);
      // A borrow of a local declared inside the block, stored into a
      // binding declared outside it, would outlive its referent: the
      // slot ends with the block while the destination keeps reading it.
      // The binding order is the extent here, because a later local
      // cannot outlive an earlier one in the same function. The store
      // reaches the reference the same way a read does: through a call,
      // an aggregate, or an alias.
      if (escapes_referent(value.type, ast.exprs[reassign.value].span,
                           reassign.place, sources)) {
        failed = true;
        return;
      }
      // Only a destination that can hold a view keeps one: storing a
      // plain value leaves nothing for a later read of the place to
      // reach back to.
      if (ast.exprs[reassign.place].kind == ast::ExprKind::Path) {
        if (const Local* target = rooted_local(reassign.place);
            target != nullptr && carries_borrow(target->type)) {
          locals[target - locals.data()].referents.assign(sources.begin(),
                                                          sources.end());
        }
      }
      Val place = place_addr(reassign.place);
      if (failed || terminated_cur()) {
        return;
      }
      if (reassign.compound) {
        // `x op= y` reads the place and stores the operation's result,
        // so the operand order matches `x op y`.
        Val loaded = materialize(place);
        if (failed) {
          return;
        }
        const ir::TypeTag tag = tag_of(loaded.type);
        if (is_scalar_operator_tag(tag)) {
          value =
              lower_scalar_binary(node.span, reassign.op, loaded, value, tag);
          if (failed) {
            return;
          }
        } else {
          // A nominal place has no backend operator: the checker
          // recorded the operator method on the place.
          const analyzer::CheckedModule::CallTarget* target =
              call_target(reassign.place);
          if (target == nullptr) {
            unsupported(node.span, "compound assignment");
            return;
          }
          value = emit_spec_call(target, node.span, loaded, value,
                                 /*has_argument=*/true);
          if (failed) {
            return;
          }
        }
      }
      ir::OperandIdx stored = use_value(value);
      emit_void(ir::Opcode::Store, {stored, place.op});
      // A store re-owns what it writes. The pass ends the value it
      // replaces and clears the flags the exits consult.
      const ir::Operand& target = builder.state().operands[place.op.idx];
      u32 local_index = 0;
      std::vector<u32> path;
      if (target.is<ir::RegisterIdx>() &&
          place_of_register(target.as_register().idx, local_index, path)) {
        record_event(OwnershipEvent::Kind::Store, local_index, std::move(path),
                     node.span);
      } else if (may_end(place.type)) {
        // An index or a projection is addressed through a computed
        // offset, so the path walk cannot name what the store replaced.
        // The address and the type it carries say enough to end it, and
        // only a place that a local of this frame owns says a value is
        // there: a store through a raw pointer claims nothing, which is
        // what lets a buffer be filled by writing one slot at a time.
        if (const Local* owned = rooted_local(reassign.place,
                                              /*through_deref=*/false)) {
          record_store_element(place.op, place.type,
                               static_cast<u32>(owned - locals.data()),
                               node.span);
        }
      }
      return;
    }
    case ast::StmtKind::Expr: {
      const ast::StmtExpr& expr = node.payload.get<ast::StmtExpr>();
      Val value = lower_moved(expr.value, nullptr);
      if (failed || terminated_cur()) {
        return;
      }
      if (may_end(value.type)) {
        // The checker warns about the unused value; ending it is what
        // discarding means. The place is consumed first so a later use
        // is refused and the owner does not end it again.
        mark_move(value);
        Val slot = value.address ? value : address_of(value);
        if (failed) {
          return;
        }
        record_drop_in_place(slot.op, value.type, node.span);
        return;
      }
      mark_move(value);
      return;
    }
    // A use binds names the checker resolved: the records name what
    // this block's reads reach, and nothing lowers.
    case ast::StmtKind::Use: {
      bind_block_use(module, stmt);
      return;
    }
  }
}

Val Lowerer::lower_block(ast::BlockIdx block,
                         const ir::TypeIdx* expected,
                         bool scope_record) {
  if (nesting_.exhausted()) {
    report_nesting(ast.blocks[block].span);
    failed = true;
    return Val{size_one, error_type(), false, false};
  }
  const base::NestingScope scope(nesting_);
  // A block that binds opens a lexical scope the debugger can name:
  // every binding lowered inside captures it, and the block's span is
  // where the scope's DIE hangs. The function body's block is the
  // subprogram scope itself, so it opens none.
  const u32 saved_scope = current_scope_;
  u32 scope_at = NO_SCOPE;
  if (scope_record && body_fn_.is_valid()) {
    LoweredPackage::DebugScope opened{body_fn_, current_scope_,
                                      ast.blocks[block].span, 0, 0};
    if (sources != nullptr) {
      if (const std::optional<std::string_view> bytes =
              sources->bytes(opened.span.file)) {
        const diag::LineColumn at =
            diag::line_column(*bytes, opened.span.offset);
        opened.line = at.line;
        opened.column = at.column;
      }
    }
    scope_at = static_cast<u32>(debug_scopes_.size());
    debug_scopes_.push_back(opened);
    current_scope_ = scope_at;
  }
  const auto leave_scope = [&] { current_scope_ = saved_scope; };
  const ast::Block& node = ast.blocks[block];
  // A desugared `comp for` in a specialization body unrolls at lowering
  // time: its body's runtime operations are emitted once per element.
  const ast::StmtNode* single =
      node.statements.size() == 1 ? &ast.stmts[node.statements[0]] : nullptr;
  if (single != nullptr && single->kind == ast::StmtKind::Decl &&
      single->payload.get<ast::StmtDecl>().for_cursor &&
      node.value.is_valid() &&
      ast.exprs[node.value].kind == ast::ExprKind::Loop &&
      ast.exprs[node.value].payload.get<ast::ExprLoop>().is_comp) {
    // The unrolled loop has no block of its own to hang a scope on;
    // the body blocks it lowers open theirs.
    leave_scope();
    return lower_comp_for(block, node.value, expected);
  }
  const u32 mark = static_cast<u32>(locals.size());
  // Comp bindings declared in this block leave with it, so a name from
  // an inner block is not visible after the block ends.
  const usize comp_mark = comp_scope_.size();
  auto leave = [&] { comp_scope_.resize(comp_mark); };
  // The block's own import frame: a use the block declares binds from
  // its statement to here, the way the checker held it.
  block_imports_.emplace_back();
  bool reachable = true;
  for (ast::StmtIdx stmt : node.statements) {
    if (failed) {
      break;
    }
    if (!reachable) {
      const u32 index = bag.emit<i18n::Key::LowerUnreachableStatement>(
          DiagCode::Unreachable, ast.stmts[stmt].span);
      (void)index;
      continue;
    }
    lower_stmt(stmt);
    if (!failed && terminated_cur()) {
      reachable = false;
    }
  }
  // A reference to a local this block declares may not be the block's
  // value: the slot ends with the block, and the binding the value
  // reaches outlives it. The borrow pass refuses the same escape
  // through `ret`; a block value reaches a binding, which it does not
  // check.
  if (!failed && reachable && !terminated_cur() && node.value.is_valid() &&
      ast.exprs[node.value].kind == ast::ExprKind::Borrow) {
    ast::ExprIdx root =
        ast.exprs[node.value].payload.get<ast::ExprBorrow>().inner;
    while (root.is_valid()) {
      const ast::ExprNode& place = ast.exprs[root];
      if (place.kind == ast::ExprKind::Field) {
        root = place.payload.get<ast::ExprField>().receiver;
      } else if (place.kind == ast::ExprKind::Index) {
        root = place.payload.get<ast::ExprIndex>().receiver;
      } else {
        break;
      }
    }
    if (root.is_valid() && ast.exprs[root].kind == ast::ExprKind::Path) {
      const ast::PathIdx path =
          ast.exprs[root].payload.get<ast::ExprPath>().idx;
      const std::span<const ast::Ident> segments = ast.paths[path].segments;
      if (segments.size() == 1) {
        const Local* local = lookup_local(segments[0].name);
        if (local != nullptr &&
            static_cast<usize>(local - locals.data()) >= mark) {
          const u32 index = bag.emit<i18n::Key::LowerBlockReferenceEscapes>(
              DiagCode::BlockReferenceEscapes, node.span, segments[0].name);
          (void)index;
          failed = true;
        }
      }
    }
  }
  // A place whose storage kept a view of a local this block declares
  // cannot be the block's value either: handing it out outlives the
  // slot the view reaches.
  if (!failed && reachable && !terminated_cur() && node.value.is_valid() &&
      kept_view_escapes(node.value, node.span, mark)) {
    failed = true;
  }
  Val value{size_one, builder.primitive(ir::TypeTag::Void), false, false};
  if (!failed && reachable && !terminated_cur()) {
    // A block's trailing value is lowered first: evaluating it can move
    // a value the block declared out, and ending a value that has
    // already left would run its destructor on nothing.
    if (node.value.is_valid()) {
      value = lower_expr(node.value, expected);
    }
    if (!failed && !terminated_cur() && scope_record) {
      record_end(mark, node.span);
    }
  } else if (!reachable && node.value.is_valid()) {
    const u32 index = bag.emit<i18n::Key::LowerUnreachableExpression>(
        DiagCode::Unreachable, ast.exprs[node.value].span);
    (void)index;
  }
  const bool bad = failed || terminated_cur();
  leave();
  leave_scope();
  block_imports_.pop_back();
  if (bad) {
    return Val{size_one, error_type(), false, false};
  }
  return value;
}

}  // namespace lowering
