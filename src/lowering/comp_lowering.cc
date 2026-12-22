// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <cstdlib>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "analyzer/types.h"
#include "ast/ast.h"
#include "comp/comp_value.h"
#include "diag/span.h"
#include "fpag/base/idx.h"
#include "fpag/base/numeric.h"
#include "fpag/str/string_interner.h"
#include "fpag/str/string_pool_id.h"
#include "ir/common.h"
#include "ir/opcode.h"
#include "ir/storage.h"
#include "ir/storage_builder.h"
#include "ir/type.h"
#include "lowering/lowerer.h"

namespace lowering {

Val Lowerer::Comp::materialize(const CompVal& value, diag::Span span) {
  struct SpanGuard {
    Lowerer& owner;
    diag::Span saved;
    SpanGuard(Lowerer& owner, diag::Span span)
        : owner(owner), saved(owner.cur_span_) {
      owner.cur_span_ = span;
    }
    ~SpanGuard() { owner.cur_span_ = saved; }
  };
  SpanGuard guard(owner_, span);
  const ir::TypeTag tag = owner_.tag_of(value.type);
  switch (value.value.tag) {
    case CompValue::Tag::Int:
    case CompValue::Tag::Bool: {
      const u64 bits = value.value.tag == CompValue::Tag::Bool
                           ? (value.value.bool_value ? 1 : 0)
                           : value.value.int_value;
      return Val{owner_.imm_from_u64(tag, value.type, bits), value.type, false,
                 false};
    }
    case CompValue::Tag::Str: {
      const bool pooled = value.value.str_id != str::INVALID_STRING_POOL_ID &&
                          value.value.str_offset == 0 &&
                          value.value.str_length == CompValue::WHOLE_STRING;
      const str::StringPoolId id =
          pooled ? value.value.str_id
                 : owner_.intern_copied(
                       comp::string_bytes(value.value, owner_.strings));
      if (id == str::INVALID_STRING_POOL_ID) {
        return Val{owner_.size_one, owner_.error_type(), false, false};
      }
      const ir::ImmutableIdx imm = owner_.builder.immutable(
          {.type = value.type, .data = {.str_id_value = id}});
      return Val{owner_.to_operand(imm, value.type), value.type, false, false};
    }
    case CompValue::Tag::Void:
      return Val{owner_.size_one, value.type, false, false};
    case CompValue::Tag::Float: {
      // The digits rounded once at evaluation; the value lands in the
      // immutable at its own type without a second rounding.
      ir::Immutable imm{.type = value.type, .data = {}};
      if (tag == ir::TypeTag::F32) {
        imm.data.f32_value = static_cast<f32>(value.value.float_value);
      } else {
        imm.data.f64_value = value.value.float_value;
      }
      const ir::ImmutableIdx built = owner_.builder.immutable(imm);
      return Val{owner_.to_operand(built, value.type), value.type, false,
                 false};
    }
    case CompValue::Tag::Tuple: {
      const ir::TupleType& shape =
          owner_.builder.state()
              .tuple_types[owner_.builder.state().types[value.type].as_tuple()];
      if (shape.elements.size() != value.value.fields.size()) {
        owner_.internal(span, "comp tuple arity");
        return Val{owner_.size_one, owner_.error_type(), false, false};
      }
      const ir::RegisterIdx addr =
          owner_.emit(ir::Opcode::Alloca, value.type, {owner_.size_one});
      for (u32 i = 0; i < static_cast<u32>(shape.elements.size()); ++i) {
        const CompVal field{value.value.fields[i], shape.elements[i]};
        Val lowered = materialize(field, span);
        if (owner_.failed) {
          return Val{owner_.size_one, owner_.error_type(), false, false};
        }
        const ir::RegisterIdx gep =
            owner_.emit(ir::Opcode::GetElementPtr, shape.elements[i],
                        {owner_.to_operand(addr, value.type), owner_.zero_i32,
                         owner_.index_operand(i)});
        owner_.emit_void(ir::Opcode::Store,
                         {owner_.use_value(lowered),
                          owner_.to_operand(gep, shape.elements[i])});
      }
      return Val{owner_.to_operand(addr, value.type), value.type, true, false};
    }
    case CompValue::Tag::Array: {
      const ir::ArrayType& shape =
          owner_.builder.state()
              .array_types[owner_.builder.state().types[value.type].as_array()];
      if (shape.count != value.value.fields.size()) {
        owner_.internal(span, "comp array arity");
        return Val{owner_.size_one, owner_.error_type(), false, false};
      }
      const ir::RegisterIdx addr =
          owner_.emit(ir::Opcode::Alloca, value.type, {owner_.size_one});
      for (u32 i = 0; i < static_cast<u32>(shape.count); ++i) {
        const CompVal field{value.value.fields[i], shape.element};
        Val lowered = materialize(field, span);
        if (owner_.failed) {
          return Val{owner_.size_one, owner_.error_type(), false, false};
        }
        const ir::RegisterIdx gep =
            owner_.emit(ir::Opcode::GetElementPtr, shape.element,
                        {owner_.to_operand(addr, value.type), owner_.zero_i32,
                         owner_.index_operand(i)});
        owner_.emit_void(
            ir::Opcode::Store,
            {owner_.use_value(lowered), owner_.to_operand(gep, shape.element)});
      }
      return Val{owner_.to_operand(addr, value.type), value.type, true, false};
    }
    case CompValue::Tag::Struct: {
      const auto* info = owner_.struct_info(value.type);
      if (info == nullptr || info->fields.size() != value.value.fields.size()) {
        owner_.internal(span, "comp struct arity");
        return Val{owner_.size_one, owner_.error_type(), false, false};
      }
      const ir::RegisterIdx addr =
          owner_.emit(ir::Opcode::Alloca, value.type, {owner_.size_one});
      for (u32 i = 0; i < static_cast<u32>(info->fields.size()); ++i) {
        const ir::TypeIdx field_type =
            owner_.field_type_of(value.type, i, span);
        if (owner_.failed) {
          return Val{owner_.size_one, owner_.error_type(), false, false};
        }
        const CompVal field{value.value.fields[i], field_type};
        Val lowered = materialize(field, span);
        if (owner_.failed) {
          return Val{owner_.size_one, owner_.error_type(), false, false};
        }
        const ir::RegisterIdx gep =
            owner_.emit(ir::Opcode::GetElementPtr, field_type,
                        {owner_.to_operand(addr, value.type), owner_.zero_i32,
                         owner_.index_operand(i)});
        owner_.emit_void(
            ir::Opcode::Store,
            {owner_.use_value(lowered), owner_.to_operand(gep, field_type)});
      }
      return Val{owner_.to_operand(addr, value.type), value.type, true, false};
    }
    case CompValue::Tag::Enum: {
      const std::vector<ir::TypeIdx> payloads =
          owner_.variant_payload(value.type, value.value.variant);
      if (payloads.size() != value.value.fields.size()) {
        owner_.internal(span, "comp variant arity");
        return Val{owner_.size_one, owner_.error_type(), false, false};
      }
      const ir::RegisterIdx addr =
          owner_.emit(ir::Opcode::Alloca, value.type, {owner_.size_one});
      owner_.emit_void(ir::Opcode::EnumTagSet,
                       {owner_.to_operand(addr, value.type),
                        owner_.disc_operand(value.value.variant)});
      if (!payloads.empty() && !owner_.is_unit_payload(payloads)) {
        // The payload lives in the place, the way a constructed variant
        // stores it; the field address is the backend's.
        const Val place{owner_.to_operand(addr, value.type), value.type, true,
                        false};
        for (usize i = 0; i < payloads.size(); ++i) {
          const CompVal field{value.value.fields[i], payloads[i]};
          Val lowered = materialize(field, span);
          if (owner_.failed) {
            return Val{owner_.size_one, owner_.error_type(), false, false};
          }
          const ir::RegisterIdx field_addr = owner_.enum_field_addr(
              place, value.type, value.value.variant, static_cast<u32>(i));
          owner_.emit_void(ir::Opcode::Store,
                           {owner_.use_value(lowered),
                            owner_.to_operand(field_addr, payloads[i])});
        }
      }
      return Val{owner_.to_operand(addr, value.type), value.type, true, false};
    }
    case CompValue::Tag::Variadic:
    case CompValue::Tag::RuntimeSlot:
      // A variadic shape and its slots are compile-time-only; a slot
      // materializes only inside a specialized expansion body.
      owner_.internal(span, "variadic shape outside comp access");
      return Val{owner_.size_one, owner_.error_type(), false, false};
  }
}

// Top-level comp evaluation: the evaluator gets the current
// instantiation as its seed and the persistent comp bindings as the
// outer scope; a failure is reported where the lowering reports.
bool Lowerer::Comp::evaluate(u32 mod, ast::ExprIdx expr, CompVal& out) {
  auto result =
      owner_.comp_.evaluate(mod, expr, owner_.cur_inst_, &owner_.comp_scope_);
  if (result.is_err()) {
    report_failure(std::move(result).unwrap_err());
    return false;
  }
  out = std::move(result).unwrap();
  return true;
}

bool Lowerer::Comp::evaluate_item(u32 mod, ast::ExprIdx init, CompVal& out) {
  auto result = owner_.comp_.evaluate_item(mod, init, owner_.cur_inst_);
  if (result.is_err()) {
    report_failure(std::move(result).unwrap_err());
    return false;
  }
  out = std::move(result).unwrap();
  return true;
}

bool Lowerer::Comp::bind_pattern(u32 mod,
                                 ast::PatternIdx pattern,
                                 const CompVal& value,
                                 CompScope& scope,
                                 diag::Span span) {
  owner_.comp_.clear_failure();
  if (!owner_.comp_.bind_pattern(mod, pattern, value, scope, span)) {
    report_failure();
    return false;
  }
  return true;
}

void Lowerer::Comp::report_failure(const analyzer::CompEval::EvalFailure& err) {
  const std::span<const diag::Span> trace(err.trace.data(), err.trace.size());
  switch (err.kind) {
    case analyzer::CompEval::Failure::Internal:
      owner_.internal(err.span, err.what);
      return;
    case analyzer::CompEval::Failure::Overflow:
      owner_.comp_overflow(err.span, trace);
      return;
    case analyzer::CompEval::Failure::DivZero:
      owner_.comp_div_zero(err.span, trace);
      return;
    case analyzer::CompEval::Failure::OutOfBounds:
      owner_.comp_oob(err.span, trace);
      return;
    case analyzer::CompEval::Failure::Budget:
      owner_.comp_budget(err.span, trace);
      return;
    case analyzer::CompEval::Failure::ExpansionCap:
      owner_.comp_expansion_cap(err.span);
      return;
    case analyzer::CompEval::Failure::Program:
    case analyzer::CompEval::Failure::None: break;
  }
  owner_.comp_not_evaluable(err.span, err.what, trace);
}

void Lowerer::Comp::report_failure() {
  report_failure(analyzer::CompEval::EvalFailure{
      owner_.comp_.failure_kind(), owner_.comp_.failure_span(),
      std::string(owner_.comp_.failure()), owner_.comp_.failure_trace()});
}

}  // namespace lowering
