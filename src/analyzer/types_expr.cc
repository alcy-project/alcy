// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "analyzer/checker.h"
#include "analyzer/diag_code.h"
#include "analyzer/fmt.h"
#include "analyzer/resolve.h"
#include "analyzer/types.h"
#include "ast/ast.h"
#include "base/name.h"
#include "base/nesting.h"
#include "comp/comp_value.h"
#include "diag/bag.h"
#include "diag/span.h"
#include "diag/suggest.h"
#include "fpag/base/numeric.h"
#include "i18n/messages.h"
#include "ir/common.h"
#include "ir/inline_asm.h"
#include "ir/seq_builder.h"
#include "ir/storage.h"
#include "ir/storage_builder.h"
#include "ir/type.h"
#include "ir/type_util.h"
#include "source/source.h"
#include "text/suggest.h"

namespace analyzer {

// Whether an operand of an operator reaches a spec: a nominal
// dispatches through its implementation and a type parameter through
// its declared bounds.
static bool operator_dispatch_tag(ir::TypeTag tag) {
  return tag == ir::TypeTag::Struct || tag == ir::TypeTag::Enum ||
         tag == ir::TypeTag::Param;
}

// Whether the item is an `extern "C" fn` definition, whose values and
// declarations use the C convention rather than the Alcy one.
static bool fn_item_is_extern_c(const ast::AstArena& ast, ast::ItemIdx item) {
  if (!item.is_valid()) {
    return false;
  }
  if (ast.items[item].kind != ast::ItemKind::Fn) {
    return false;
  }
  return ast.items[item].payload.get<ast::ItemFn>().is_extern_c;
}

// Patterns

void Checker::collect_pattern_idents(ast::PatternIdx pattern,
                                     std::vector<std::string_view>& out) const {
  switch (ast.patterns[pattern].kind) {
    case ast::PatternKind::Wildcard:
    case ast::PatternKind::Literal:
    case ast::PatternKind::Range: return;
    case ast::PatternKind::Ident: {
      out.push_back(ast.patterns[pattern].payload.ident.name.name);
      return;
    }
    case ast::PatternKind::Name: {
      const ast::PathIdx path = ast.patterns[pattern].payload.name.path;
      out.push_back(ast.paths[path].segments.back().name);
      return;
    }
    case ast::PatternKind::MutIdent: {
      out.push_back(ast.patterns[pattern].payload.mut_ident.name.name);
      return;
    }
    case ast::PatternKind::Tuple: {
      for (ast::PatternIdx element :
           ast.patterns[pattern].payload.tuple.elements) {
        collect_pattern_idents(element, out);
      }
      return;
    }
    case ast::PatternKind::Struct: {
      for (const ast::FieldPattern& field :
           ast.patterns[pattern].payload.strukt.fields) {
        collect_pattern_idents(field.pattern, out);
      }
      return;
    }
    case ast::PatternKind::Ref: {
      collect_pattern_idents(ast.patterns[pattern].payload.ref.inner, out);
      return;
    }
    case ast::PatternKind::Or: {
      for (ast::PatternIdx alt :
           ast.patterns[pattern].payload.or_pat.alternatives) {
        collect_pattern_idents(alt, out);
      }
      return;
    }
  }
}

void Checker::bind_error_idents(u32 module, ast::PatternIdx pattern) {
  std::vector<std::string_view> names;
  collect_pattern_idents(pattern, names);
  (void)module;
  for (std::string_view name : names) {
    scopes.back().emplace_back(name, error_type(), false);
  }
}
// A binding behind a reference yields a shared reference to the field:
// a place behind a borrow binds as the borrow does.
ir::TypeIdx Checker::borrow_binding(ir::TypeIdx type, bool by_ref) {
  if (!by_ref) {
    return type;
  }
  return builder.reference_type(type, bind_mut_ref_);
}

// Whether a scrutinee reads through a reference: a place reached by a
// dereference is borrowed, so its bindings are references too.
bool Checker::reads_through_ref(ast::ExprIdx expr) const {
  const ast::ExprNode& node = ast.exprs[expr];
  switch (node.kind) {
    case ast::ExprKind::Deref: return true;
    case ast::ExprKind::Field:
      return reads_through_ref(node.payload.get<ast::ExprField>().receiver);
    case ast::ExprKind::Index:
      return reads_through_ref(node.payload.get<ast::ExprIndex>().receiver);
    default: return false;
  }
}

bool Checker::bind_pattern(u32 module,
                           ast::PatternIdx pattern,
                           ir::TypeIdx type,
                           bool by_ref,
                           bool own_fn) {
  const bool comp = bind_comp_known || comp_eval_depth > 0;
  const ast::PatternNode& node = ast.patterns[pattern];
  switch (node.kind) {
    case ast::PatternKind::Wildcard: return false;
    case ast::PatternKind::Ident: {
      Local local(node.payload.ident.name.name, borrow_binding(type, by_ref),
                  false);
      local.comp_known = comp;
      local.own_fn = own_fn;
      local.span = node.payload.ident.name.span;
      scopes.back().push_back(local);
      return false;
    }
    case ast::PatternKind::MutIdent: {
      Local local(node.payload.mut_ident.name.name,
                  borrow_binding(type, by_ref), true);
      local.comp_known = comp;
      local.own_fn = own_fn;
      local.span = node.payload.mut_ident.name.span;
      scopes.back().push_back(local);
      return false;
    }
    case ast::PatternKind::Range: {
      const ast::PatternRange& range = node.payload.range;
      const ir::TypeIdx start = check_literal(range.start, &type);
      check_literal(range.end, &start);
      return true;
    }
    case ast::PatternKind::Literal: {
      // A string literal pattern is deferred (docs/spec/deferred.md):
      // the view is two words, so the arm's test cannot be the one
      // machine compare the other literal kinds lower to. Refusing it
      // here keeps the refusal ahead of the lowering's compare.
      if (ast.literals[node.payload.literal.value].kind ==
          ast::LiteralKind::String) {
        const u32 index = bag.emit<i18n::Key::AnalyzerStringPatternDeferred>(
            DiagCode::UnsupportedType, node.span);
        (void)index;
        return true;
      }
      check_literal(node.payload.literal.value, &type);
      return true;
    }
    case ast::PatternKind::Name: {
      const ast::PathIdx path = node.payload.name.path;
      if (node.binding_context) {
        const ast::Ident only = ast.paths[path].segments.back();
        ast::PatternNode& mutable_node = ast.patterns[pattern];
        mutable_node.kind = ast::PatternKind::Ident;
        mutable_node.payload.ident = ast::PatternIdent{.name = only};
        return bind_pattern(module, pattern, type, by_ref, own_fn);
      }
      PathValue resolved;
      if (resolve_variant_path(module, path, resolved)) {
        if (resolved.kind != PathValue::Kind::TupleVariant) {
          const u32 index = bag.emit<i18n::Key::AnalyzerNotTupleVariant>(
              DiagCode::TypeMismatch, node.span);
          (void)index;
          bind_error_idents(module, pattern);
          return true;
        }
        std::vector<ir::TypeIdx> payloads;
        if (!is_error(resolved.type)) {
          unify(type, resolved.type, node.span, "unit variant pattern");
          payloads = variant_payloads(resolved, type, node.span);
        } else {
          const GenericInstance* instance =
              generic_instance_for(nominal_index(resolved.enom), type);
          if (instance == nullptr) {
            const u32 index =
                bag.emit<i18n::Key::AnalyzerVariantNotInMatchedType>(
                    DiagCode::TypeMismatch, node.span);
            (void)index;
            bind_error_idents(module, pattern);
            return true;
          }
          const GenericScope kept = push_generic_scope(*instance);
          payloads = variant_payloads(resolved, type, node.span);
          pop_generic_scope(kept);
        }
        if (!payloads.empty()) {
          const u32 index = bag.emit<i18n::Key::AnalyzerVariantFieldArity>(
              DiagCode::ArityError, node.span, 0, "s", payloads.size());
          (void)index;
          bind_error_idents(module, pattern);
          return true;
        }
        // Lowering reads the shape the name resolved to, not the name
        // itself: make the resolution visible in the tree.
        ast::PatternNode& mutable_node = ast.patterns[pattern];
        mutable_node.kind = ast::PatternKind::Tuple;
        mutable_node.payload.tuple =
            ast::PatternTuple{.path = path, .elements = {}};
        return true;
      }
      const ast::Path& name_path = ast.paths[path];
      if (name_path.segments.size() == 1) {
        ast::PatternNode& mutable_node = ast.patterns[pattern];
        mutable_node.kind = ast::PatternKind::Ident;
        mutable_node.payload.ident =
            ast::PatternIdent{.name = name_path.segments[0]};
        return bind_pattern(module, pattern, type, by_ref, own_fn);
      }
      bind_error_idents(module, pattern);
      return true;
    }

    case ast::PatternKind::Tuple: {
      if (node.payload.tuple.path.is_valid()) {
        PathValue resolved;
        if (!resolve_variant_path(module, node.payload.tuple.path, resolved)) {
          bind_error_idents(module, pattern);
          return true;
        }
        if (resolved.kind != PathValue::Kind::TupleVariant) {
          const u32 index = bag.emit<i18n::Key::AnalyzerNotTupleVariant>(
              DiagCode::TypeMismatch, node.span);
          (void)index;
          bind_error_idents(module, pattern);
          return true;
        }
        std::vector<ir::TypeIdx> payloads;
        if (!is_error(resolved.type)) {
          unify(type, resolved.type, node.span, "tuple variant pattern");
          payloads = variant_payloads(resolved, type, node.span);
        } else {
          // Generic enum: the scrutinee selects the instantiation.
          const GenericInstance* instance =
              generic_instance_for(nominal_index(resolved.enom), type);
          if (instance == nullptr) {
            const u32 index =
                bag.emit<i18n::Key::AnalyzerVariantNotInMatchedType>(
                    DiagCode::TypeMismatch, node.span);
            (void)index;
            bind_error_idents(module, pattern);
            return true;
          }
          const GenericScope kept = push_generic_scope(*instance);
          payloads = variant_payloads(resolved, type, node.span);
          pop_generic_scope(kept);
        }
        const std::span<const ast::PatternIdx> elements =
            node.payload.tuple.elements;
        if (payloads.size() != elements.size()) {
          const u32 index = bag.emit<i18n::Key::AnalyzerVariantFieldArity>(
              DiagCode::ArityError, node.span, payloads.size(),
              payloads.size() == 1 ? "" : "s", elements.size());
          (void)index;
          bind_error_idents(module, pattern);
          return true;
        }
        bool refutable = true;
        for (usize i = 0; i < payloads.size(); ++i) {
          refutable = bind_pattern(module, elements[i], payloads[i], by_ref) &&
                      refutable;
        }
        return refutable;
      }
      if (tag_of(type) != ir::TypeTag::Tuple) {
        unify(type, builder.tuple_type({ir::TypeIdx(0), 0}), node.span,
              "tuple pattern");
        bind_error_idents(module, pattern);
        return false;
      }
      const ir::TupleType tuple_type =
          builder.tuple_types()[builder.types()[type].as_tuple()];
      const std::span<const ast::PatternIdx> elements =
          node.payload.tuple.elements;
      if (tuple_type.elements.size() != elements.size()) {
        const u32 index = bag.emit<i18n::Key::AnalyzerTuplePatternArity>(
            DiagCode::ArityError, node.span, elements.size(),
            tuple_type.elements.size());
        (void)index;
        bind_error_idents(module, pattern);
        return false;
      }
      bool refutable = false;
      for (u32 i = 0; i < static_cast<u32>(elements.size()); ++i) {
        // A field slot is a contiguity copy; a nested pattern names
        // the type behind it (a generic variant instance most of all).
        if (bind_pattern(module, elements[i],
                         type_origin(tuple_type.elements[i]), by_ref)) {
          refutable = true;
        }
      }
      return refutable;
    }
    case ast::PatternKind::Struct: {
      NominalEntry* nominal =
          resolve_struct_path(module, node.payload.strukt.path);
      if (nominal == nullptr) {
        bind_error_idents(module, pattern);
        return false;
      }
      ir::TypeIdx struct_type = error_type();
      GenericScope kept{type_params.size(), value_params.size()};
      if (nominal_params(*nominal).empty()) {
        struct_type = intern_nominal(*nominal);
      } else {
        const GenericInstance* instance =
            generic_instance_for(nominal_index(nominal), type);
        if (instance == nullptr) {
          const u32 index = bag.emit<i18n::Key::AnalyzerStructNotInMatchedType>(
              DiagCode::TypeMismatch, node.span);
          (void)index;
          bind_error_idents(module, pattern);
          return false;
        }
        struct_type = instance->type;
        kept = push_generic_scope(*instance);
      }
      unify(type, struct_type, node.span, "struct pattern");
      const ast::ItemNode& decl = ast.items[nominal->item];
      const ir::StructType struct_type_shape =
          builder.struct_types()[builder.types()[struct_type].as_struct()];
      bool refutable = false;
      for (const ast::FieldPattern& field : node.payload.strukt.fields) {
        u32 index = 0;
        bool found = false;
        bool is_pub = false;
        diag::Span declaration{};
        for (const ast::ItemStructField& decl_field :
             decl.payload.get<ast::ItemStruct>().fields) {
          if (decl_field.name.name == field.name.name) {
            found = true;
            is_pub = decl_field.is_pub;
            declaration = decl_field.name.span;
            break;
          }
          ++index;
        }
        if (!found) {
          const u32 diag =
              diag::emit_did_you_mean<i18n::Key::AnalyzerUnknownField,
                                      i18n::Key::AnalyzerDidYouMean>(
                  bag, DiagCode::UnknownValue, field.name.span,
                  spelling_field_in_struct(*nominal, field.name.name),
                  field.name.span, field.name.name);
          (void)diag;
          bind_error_idents(module, field.pattern);
          continue;
        }
        modules[module].references.push_back({field.name.span, declaration});
        (void)check_field_access(module, nominal->module, is_pub,
                                 field.name.span, field.name.name,
                                 nominal->name);
        if (bind_pattern(module, field.pattern,
                         type_origin(struct_type_shape.fields[index]),
                         by_ref)) {
          refutable = true;
        }
      }
      pop_generic_scope(kept);
      return refutable;
    }
    case ast::PatternKind::Ref: {
      const ir::TypeTag tag = tag_of(type);
      if ((node.payload.ref.is_mut && tag != ir::TypeTag::MutRef) ||
          (!node.payload.ref.is_mut && tag != ir::TypeTag::Ref)) {
        const u32 index = bag.emit<i18n::Key::AnalyzerReferencePatternType>(
            DiagCode::TypeMismatch, node.span);
        (void)index;
        bind_error_idents(module, pattern);
        return false;
      }
      const ir::TypeIdx pointee =
          builder.ref_types()[builder.types()[type].as_ref()].pointee;
      return bind_pattern(module, node.payload.ref.inner, pointee, false);
    }
    case ast::PatternKind::Or: {
      const std::span<const ast::PatternIdx> alternatives =
          node.payload.or_pat.alternatives;
      if (alternatives.empty()) {
        return false;
      }
      const usize alt0_start = scopes.back().size();
      bool refutable = bind_pattern(module, alternatives[0], type, by_ref);
      const usize base = scopes.back().size();
      for (usize i = 1; i < alternatives.size(); ++i) {
        const usize mark = scopes.back().size();
        if (bind_pattern(module, alternatives[i], type, by_ref)) {
          refutable = true;
        }
        // Every alternative must bind the same names; extras are
        // dropped with a diagnostic.
        for (usize j = mark; j < scopes.back().size(); ++j) {
          bool found = false;
          for (usize k = alt0_start; k < base; ++k) {
            if (scopes.back()[k].name == scopes.back()[j].name) {
              found = true;
              break;
            }
          }
          if (!found) {
            const u32 index =
                bag.emit<i18n::Key::AnalyzerOrPatternBindsDifferentNames>(
                    DiagCode::InvalidOperation,
                    ast.patterns[alternatives[i]].span);
            (void)index;
          }
        }
        scopes.back().truncate(mark);
      }
      return refutable;
    }
  }
}

// Expressions

bool Checker::is_unsuffixed_int_literal(ast::ExprIdx expr) const {
  const ast::ExprNode& node = ast.exprs[expr];
  if (node.kind != ast::ExprKind::Literal) {
    return false;
  }
  const ast::Literal& value =
      ast.literals[node.payload.get<ast::ExprLiteral>().value];
  if (value.kind != ast::LiteralKind::Integer) {
    return false;
  }
  return !comp::has_type_suffix(value.spelling);
}

bool Checker::is_unsuffixed_float_literal(ast::ExprIdx expr) const {
  const ast::ExprNode& node = ast.exprs[expr];
  if (node.kind != ast::ExprKind::Literal) {
    return false;
  }
  const ast::Literal& value =
      ast.literals[node.payload.get<ast::ExprLiteral>().value];
  if (value.kind != ast::LiteralKind::Float) {
    return false;
  }
  return !comp::has_type_suffix(value.spelling);
}

bool Checker::is_bare_int_literal(ast::ExprIdx expr) const {
  const ast::ExprNode& node = ast.exprs[expr];
  if (node.kind != ast::ExprKind::Literal) {
    return false;
  }
  const ast::Literal& value =
      ast.literals[node.payload.get<ast::ExprLiteral>().value];
  if (value.kind != ast::LiteralKind::Integer) {
    return false;
  }
  const std::string_view spelling = value.spelling;
  for (char c : spelling) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
      return false;
    }
  }
  return true;
}

// Structural comp-known-ness over checked expressions: literals,
// comp-known locals and literal consts, and pure combinations
// thereof. Calls count when their arguments are comp-known and the
// callee is not an intrinsic (print/panic never are).
bool Checker::comp_known_value(u32 module,
                               ast::ExprIdx expr,
                               ir::TypeIdx type) const {
  return expr_comp_known(module, expr) && type_comp_known(type);
}

bool Checker::type_comp_known(ir::TypeIdx type) const {
  std::vector<u32> stack;
  return type_comp_known_visit(type, stack);
}

bool Checker::type_comp_known_visit(ir::TypeIdx type,
                                    std::vector<u32>& stack) const {
  for (u32 entry : stack) {
    if (entry == type.idx) {
      // A type that contains itself in value position has no value to
      // carry, comp-known or otherwise.
      return false;
    }
  }
  stack.push_back(type.idx);
  const ir::TypeNode node = builder.types()[type];
  bool known = true;
  switch (node.tag) {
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
    case ir::TypeTag::Str: break;
    case ir::TypeTag::Array:
      known = type_comp_known_visit(
          builder.array_types()[node.as_array()].element, stack);
      break;
    case ir::TypeTag::Tuple:
      for (ir::TypeIdx element :
           builder.tuple_types()[node.as_tuple()].elements) {
        if (!type_comp_known_visit(element, stack)) {
          known = false;
          break;
        }
      }
      break;
    case ir::TypeTag::Struct:
      for (ir::TypeIdx field :
           builder.struct_types()[node.as_struct()].fields) {
        if (!type_comp_known_visit(field, stack)) {
          known = false;
          break;
        }
      }
      break;
    case ir::TypeTag::Enum: {
      const ir::EnumType shape = builder.enum_types()[node.as_enum()];
      for (ir::EnumVariantTypeIdx variant : shape.variants) {
        for (ir::TypeIdx payload :
             builder.enum_variant_types()[variant].fields) {
          if (!type_comp_known_visit(payload, stack)) {
            known = false;
            break;
          }
        }
        if (!known) {
          break;
        }
      }
      break;
    }
    default:
      // The error marker is not a value the user wrote; a failed
      // resolution has its own diagnostic and this predicate should not
      // add another.
      known = node.tag == ir::TypeTag::Error;
      break;
  }
  stack.pop_back();
  return known;
}

bool Checker::expr_comp_known(u32 module,
                              ast::ExprIdx expr,
                              std::span<const std::string_view> bound) const {
  const ast::ExprNode& node = ast.exprs[expr];
  switch (node.kind) {
    case ast::ExprKind::Literal: {
      const ast::Literal& value =
          ast.literals[node.payload.get<ast::ExprLiteral>().value];
      return value.kind == ast::LiteralKind::Integer ||
             value.kind == ast::LiteralKind::Bool ||
             value.kind == ast::LiteralKind::String;
    }
    case ast::ExprKind::Path: {
      const ast::PathIdx path = node.payload.get<ast::ExprPath>().idx;
      const std::span<const ast::Ident> segments = ast.paths[path].segments;
      if (segments.size() != 1) {
        // A unit variant is a value with no fields. The checker records
        // every variant it resolves, and an argument is checked before
        // this predicate reads it, so the table names the ones that are
        // comp-known.
        for (const CheckedModule::VariantUse& use : modules[module].variants) {
          if (use.path.idx == path.idx) {
            return true;
          }
        }
        if (const auto* constant = modules[module].associated_const_of(path)) {
          return type_comp_known(constant->type);
        }
        return false;
      }
      // A binding a surrounding pattern or declaration introduced is
      // comp-known because the value it matched or was built from is.
      for (std::string_view name : bound) {
        if (name == segments[0].name) {
          return true;
        }
      }
      if (const Local* local = lookup_local(segments[0].name)) {
        return local->comp_known;
      }
      // A value parameter is a compile-time constant by construction.
      if (value_param(segments[0].name) != nullptr) {
        return true;
      }
      if (!is_const_item(module, path)) {
        return false;
      }
      // The binding is a `const`, but the engine carries only the types
      // a comp-known value can have: a `const K: f64` names no value it
      // can read, and refusing it here is what keeps the evaluator's own
      // `literal is not comp-evaluable` off a user's path.
      const CheckedModule::StaticInfo* info = analyzer::find_static(
          statics_index(), modules, tree, module, segments[0].name);
      if (info == nullptr) {
        // A use the block declares binds the const it names lexically;
        // the type reads in the module the import reached.
        if (const ScopedBinding* binding =
                find_scoped_import(segments[0].name, Namespace::Value)) {
          info = analyzer::find_static(statics_index(), modules, tree,
                                       binding->import.target_module,
                                       binding->import.member);
        }
      }
      return info != nullptr && type_comp_known(info->type);
    }
    case ast::ExprKind::Unary:
      return expr_comp_known(module, node.payload.get<ast::ExprUnary>().inner,
                             bound);
    case ast::ExprKind::Borrow:
      return expr_comp_known(module, node.payload.get<ast::ExprBorrow>().inner,
                             bound);
    case ast::ExprKind::Deref:
      return expr_comp_known(module, node.payload.get<ast::ExprDeref>().inner,
                             bound);
    case ast::ExprKind::Binary:
      return expr_comp_known(module, node.payload.get<ast::ExprBinary>().lhs,
                             bound) &&
             expr_comp_known(module, node.payload.get<ast::ExprBinary>().rhs,
                             bound);
    case ast::ExprKind::Cast:
      return expr_comp_known(module, node.payload.get<ast::ExprCast>().inner,
                             bound);
    case ast::ExprKind::Tuple: {
      for (ast::ExprIdx element : node.payload.get<ast::ExprTuple>().elements) {
        if (!expr_comp_known(module, element, bound)) {
          return false;
        }
      }
      return true;
    }
    case ast::ExprKind::Array: {
      const ast::ExprArray& array = node.payload.get<ast::ExprArray>();
      if (array.repeat.is_valid()) {
        return expr_comp_known(module, array.repeat, bound);
      }
      for (ast::ExprIdx element : array.elements) {
        if (!expr_comp_known(module, element, bound)) {
          return false;
        }
      }
      return true;
    }
    case ast::ExprKind::Struct: {
      for (const ast::ExprFieldInit& field :
           node.payload.get<ast::ExprStruct>().init) {
        if (!expr_comp_known(module, field.value, bound)) {
          return false;
        }
      }
      return !node.payload.get<ast::ExprStruct>().base_expr.is_valid() ||
             expr_comp_known(
                 module, node.payload.get<ast::ExprStruct>().base_expr, bound);
    }
    case ast::ExprKind::Field:
      return expr_comp_known(
          module, node.payload.get<ast::ExprField>().receiver, bound);
    case ast::ExprKind::Index:
      return expr_comp_known(
                 module, node.payload.get<ast::ExprIndex>().receiver, bound) &&
             expr_comp_known(module, node.payload.get<ast::ExprIndex>().index,
                             bound);
    case ast::ExprKind::Call: {
      for (ast::ExprIdx arg : node.payload.get<ast::ExprCall>().args) {
        if (!expr_comp_known(module, arg, bound)) {
          return false;
        }
      }
      const ast::ExprIdx callee = node.payload.get<ast::ExprCall>().callee;
      if (ast.exprs[callee].kind != ast::ExprKind::Path) {
        return false;
      }
      const ast::PathIdx path =
          ast.exprs[callee].payload.get<ast::ExprPath>().idx;
      const std::span<const ast::Ident> segments = ast.paths[path].segments;
      if (segments.size() == 1) {
        const std::string_view name = segments[0].name;
        if (name == "print" || name == "println" || name == "eprint" ||
            name == "eprintln" || name == "panic") {
          return false;
        }
      }
      return true;
    }
    case ast::ExprKind::MethodCall: {
      if (!expr_comp_known(module,
                           node.payload.get<ast::ExprMethodCall>().receiver,
                           bound)) {
        return false;
      }
      for (ast::ExprIdx arg : node.payload.get<ast::ExprMethodCall>().args) {
        if (!expr_comp_known(module, arg, bound)) {
          return false;
        }
      }
      return true;
    }
    case ast::ExprKind::Question:
      return expr_comp_known(
          module, node.payload.get<ast::ExprQuestion>().inner, bound);
    case ast::ExprKind::If: {
      const ast::ExprIf& if_node = node.payload.get<ast::ExprIf>();
      const ast::Cond& cond = ast.conds[if_node.cond];
      if (cond.is_pattern) {
        if (!expr_comp_known(module, cond.init, bound)) {
          return false;
        }
        // The pattern's bindings are comp-known in the then-block
        // because the scrutinee they matched is.
        std::vector<std::string_view> names(bound.begin(), bound.end());
        collect_pattern_idents(cond.pattern, names);
        if (!expr_comp_known_block(module, if_node.then_block, names)) {
          return false;
        }
      } else if (!expr_comp_known(module, cond.value, bound) ||
                 !expr_comp_known_block(module, if_node.then_block, bound)) {
        return false;
      }
      return !if_node.else_block.is_valid() ||
             expr_comp_known_block(module, if_node.else_block, bound);
    }
    case ast::ExprKind::Match: {
      const ast::ExprMatch& match = node.payload.get<ast::ExprMatch>();
      if (!expr_comp_known(module, match.scrutinee, bound)) {
        return false;
      }
      for (const ast::ExprMatchArm& arm : match.arms) {
        std::vector<std::string_view> names(bound.begin(), bound.end());
        collect_pattern_idents(arm.pattern, names);
        if (arm.guard.is_valid() &&
            !expr_comp_known(module, arm.guard, names)) {
          return false;
        }
        if (!expr_comp_known(module, arm.body, names)) {
          return false;
        }
      }
      return true;
    }
    case ast::ExprKind::Block:
      return expr_comp_known_block(
          module, node.payload.get<ast::ExprBlock>().block, bound);
    case ast::ExprKind::Loop:
      return expr_comp_known_block(
          module, node.payload.get<ast::ExprLoop>().body, bound);
    case ast::ExprKind::While: {
      const ast::ExprWhile& while_node = node.payload.get<ast::ExprWhile>();
      const ast::Cond& cond = ast.conds[while_node.cond];
      if (cond.is_pattern) {
        if (!expr_comp_known(module, cond.init, bound)) {
          return false;
        }
        std::vector<std::string_view> names(bound.begin(), bound.end());
        collect_pattern_idents(cond.pattern, names);
        return expr_comp_known_block(module, while_node.body, names);
      }
      return expr_comp_known(module, cond.value, bound) &&
             expr_comp_known_block(module, while_node.body, bound);
    }
    case ast::ExprKind::Break:
    case ast::ExprKind::Continue: return true;
    case ast::ExprKind::Return:
    case ast::ExprKind::Range:
    case ast::ExprKind::Closure:
    case ast::ExprKind::Asm: return false;
  }
}

bool Checker::expr_comp_known_block(
    u32 module,
    ast::BlockIdx block,
    std::span<const std::string_view> bound) const {
  const ast::Block& node = ast.blocks[block];
  // A declaration's bindings join the known set for the statements after
  // it and for the block's own value.
  std::vector<std::string_view> names(bound.begin(), bound.end());
  for (ast::StmtIdx stmt : node.statements) {
    const ast::StmtNode& stmt_node = ast.stmts[stmt];
    if (stmt_node.kind == ast::StmtKind::Decl) {
      const ast::StmtDecl& decl = stmt_node.payload.get<ast::StmtDecl>();
      if (!expr_comp_known(module, decl.init, names)) {
        return false;
      }
      collect_pattern_idents(decl.pattern, names);
      continue;
    }
    if (stmt_node.kind == ast::StmtKind::Reassign) {
      const ast::StmtReassign& reassign =
          stmt_node.payload.get<ast::StmtReassign>();
      if (ast.exprs[reassign.place].kind != ast::ExprKind::Path ||
          !expr_comp_known(module, reassign.value, names)) {
        return false;
      }
      continue;
    }
    if (stmt_node.kind == ast::StmtKind::Expr) {
      const ast::ExprKind kind =
          ast.exprs[stmt_node.payload.get<ast::StmtExpr>().value].kind;
      if (kind == ast::ExprKind::Break || kind == ast::ExprKind::Continue) {
        continue;
      }
    }
    // A use binds names for the reads that follow it; it holds no
    // value of its own.
    if (stmt_node.kind == ast::StmtKind::Use) {
      continue;
    }
    return false;
  }
  return !node.value.is_valid() || expr_comp_known(module, node.value, names);
}

// Checks operands of a binary operator: same-type numerics, with an
// unsuffixed literal taking the other operand's type when the classes
// match (so `x + 42` works for any integer x and `y * 2.0` for any
// float y, without an annotation). A numeric expectation reaches both
// operands, so `1 + 2` and `1.0 * 2.0` adopt an annotated type the way
// a lone literal does.
ir::TypeIdx Checker::check_binary_operands(u32 module,
                                           ast::ExprIdx lhs,
                                           ast::ExprIdx rhs,
                                           diag::Span span,
                                           std::string_view what,
                                           const ir::TypeIdx* expected) {
  const ir::TypeIdx* operand_expected =
      (expected != nullptr &&
       (is_integer_tag(tag_of(*expected)) || is_float_tag(tag_of(*expected)) ||
        tag_of(*expected) == ir::TypeTag::Param))
          ? expected
          : nullptr;
  // An unsuffixed literal takes the other operand's type within its own
  // class - digits that spell an integer adopt an integer operand, a
  // float literal adopts a float one - so the sibling is checked first:
  // ranking the literal against the default would report a magnitude or
  // a width the position holds.
  ir::TypeIdx left = ir::TypeIdx::invalid();
  ir::TypeIdx right = ir::TypeIdx::invalid();
  const auto is_char_lit = [&](ast::ExprIdx expr) {
    const ast::ExprNode& node = ast.exprs[expr];
    return node.kind == ast::ExprKind::Literal &&
           ast.literals[node.payload.get<ast::ExprLiteral>().value].kind ==
               ast::LiteralKind::Char;
  };
  if (is_char_lit(lhs) != is_char_lit(rhs)) {
    const ast::ExprIdx literal = is_char_lit(lhs) ? lhs : rhs;
    const ast::ExprIdx sibling = is_char_lit(lhs) ? rhs : lhs;
    const ir::TypeIdx sibling_type =
        check_expr(module, sibling, operand_expected);
    const ir::TypeIdx* adopt =
        tag_of(sibling_type) == ir::TypeTag::Rune ? &sibling_type : nullptr;
    const ir::TypeIdx literal_type = check_expr(module, literal, adopt);
    left = is_char_lit(lhs) ? literal_type : sibling_type;
    right = is_char_lit(lhs) ? sibling_type : literal_type;
    if (is_error(left)) {
      return right;
    }
    if (is_error(right)) {
      return left;
    }
    if (types_equal(left, right)) {
      return left;
    }
    const ir::TypeTag lt = tag_of(left);
    const ir::TypeTag rt = tag_of(right);
    if ((lt == ir::TypeTag::Char && rt == ir::TypeTag::Rune) ||
        (lt == ir::TypeTag::Rune && rt == ir::TypeTag::Char)) {
      const u32 index = bag.emit<i18n::Key::AnalyzerCharRuneBinaryMismatch>(
          DiagCode::TypeMismatch, span);
      (void)index;
      return error_type();
    }
    const u32 index = bag.emit<i18n::Key::AnalyzerTypeMismatch>(
        DiagCode::TypeMismatch, span, what, pretty_tag(lt), pretty_tag(rt));
    (void)index;
    return error_type();
  }
  const bool lhs_literal =
      is_unsuffixed_int_literal(lhs) || is_unsuffixed_float_literal(lhs);
  const bool rhs_literal =
      is_unsuffixed_int_literal(rhs) || is_unsuffixed_float_literal(rhs);
  if (lhs_literal != rhs_literal) {
    const ast::ExprIdx literal = lhs_literal ? lhs : rhs;
    const ast::ExprIdx sibling = lhs_literal ? rhs : lhs;
    const ir::TypeIdx sibling_type =
        check_expr(module, sibling, operand_expected);
    const ir::TypeTag sibling_tag = tag_of(sibling_type);
    const bool adopts =
        is_unsuffixed_int_literal(literal)
            ? is_integer_tag(sibling_tag) || sibling_tag == ir::TypeTag::Param
            : is_float_tag(sibling_tag) || sibling_tag == ir::TypeTag::Param;
    const ir::TypeIdx literal_type =
        check_expr(module, literal, adopts ? &sibling_type : operand_expected);
    left = lhs_literal ? literal_type : sibling_type;
    right = lhs_literal ? sibling_type : literal_type;
  } else {
    left = check_expr(module, lhs, operand_expected);
    right = check_expr(module, rhs, operand_expected);
  }
  if (is_error(left)) {
    return right;
  }
  if (is_error(right)) {
    return left;
  }
  if (types_equal(left, right)) {
    return left;
  }
  const ir::TypeTag lt = tag_of(left);
  const ir::TypeTag rt = tag_of(right);
  if ((lt == ir::TypeTag::Char && rt == ir::TypeTag::Rune) ||
      (lt == ir::TypeTag::Rune && rt == ir::TypeTag::Char)) {
    const u32 index = bag.emit<i18n::Key::AnalyzerCharRuneBinaryMismatch>(
        DiagCode::TypeMismatch, span);
    (void)index;
    return error_type();
  }
  const u32 index = bag.emit<i18n::Key::AnalyzerTypeMismatch>(
      DiagCode::TypeMismatch, span, what, pretty_tag(lt), pretty_tag(rt));
  (void)index;
  return error_type();
}

const std::vector<diag::Span>& Checker::param_spans_of(ast::ItemIdx item) {
  static const std::vector<diag::Span> none;
  if (!item.is_valid() || ast.items[item].kind != ast::ItemKind::Fn) {
    return none;
  }
  const auto found = param_spans_cache_.find(item.idx);
  if (found != param_spans_cache_.end()) {
    return found->second;
  }
  std::vector<diag::Span> spans;
  for (const ast::ItemFnParam& param :
       ast.items[item].payload.get<ast::ItemFn>().params) {
    spans.push_back(param.type.is_valid() ? ast.types[param.type].span
                                          : diag::Span{});
  }
  return param_spans_cache_.emplace(item.idx, std::move(spans)).first->second;
}

void Checker::check_call_args(u32 module,
                              std::span<const ast::ExprIdx> args,
                              const std::vector<ir::TypeIdx>& params,
                              const std::vector<bool>& comp_params,
                              diag::Span span,
                              std::string_view what,
                              bool skip_first,
                              bool variadic,
                              ir::TypeIdx variadic_element,
                              std::span<const diag::Span> param_spans) {
  const usize fixed = skip_first ? 1 : 0;
  if (variadic ? args.size() + fixed < params.size()
               : args.size() + fixed != params.size()) {
    const u32 index = bag.emit<i18n::Key::AnalyzerCallArityMismatch>(
        DiagCode::ArityError, span, what, params.size() - fixed,
        (params.size() - fixed) == 1 ? "" : "s", args.size());
    (void)index;
    return;
  }
  for (usize i = 0; i < args.size(); ++i) {
    // Collected variadic arguments have no declared parameter: their
    // types are the shape the callee reads at compile time.
    if (variadic && fixed + i >= params.size()) {
      if (variadic_element.is_valid()) {
        const ir::TypeIdx actual =
            check_expr(module, args[i], &variadic_element);
        std::optional<diag::Span> element_origin;
        if (!param_spans.empty() &&
            param_spans.back().file != source::UNKNOWN_FILE) {
          element_origin = param_spans.back();
        }
        unify(variadic_element, actual, ast.exprs[args[i]].span,
              "variadic argument", element_origin);
      } else {
        check_expr(module, args[i], nullptr);
      }
      continue;
    }
    const ir::TypeIdx param = params[fixed + i];
    const bool comp_required =
        comp_eval_depth > 0 ||
        (fixed + i < comp_params.size() && comp_params[fixed + i]);
    if (comp_required) {
      ++comp_argument_depth_;
    }
    const diag::Span saved_expected_span = expected_span;
    expected_span =
        fixed + i < param_spans.size() ? param_spans[fixed + i] : diag::Span{};
    const ir::TypeIdx actual = check_expr(module, args[i], &param);
    expected_span = saved_expected_span;
    if (comp_required) {
      --comp_argument_depth_;
    }
    std::optional<diag::Span> param_origin;
    if (fixed + i < param_spans.size() &&
        param_spans[fixed + i].file != source::UNKNOWN_FILE) {
      param_origin = param_spans[fixed + i];
    }
    unify(param, actual, ast.exprs[args[i]].span, "argument", param_origin);
    // The argument's type must admit a comp-known value as well as its
    // expression shape: `&K` borrows a const, which the expression rule
    // admits, but the engine carries no reference and the evaluator
    // would refuse it later, off the argument's own span.
    if (comp_required && !comp_checked_in_scope(args[i]) &&
        !comp_known_value(module, args[i], actual)) {
      if (comp_eval_depth > 0) {
        const u32 index = bag.emit<i18n::Key::AnalyzerCompArgument>(
            DiagCode::NotCompKnown, ast.exprs[args[i]].span);
        (void)index;
      } else {
        const u32 index = bag.emit<i18n::Key::AnalyzerCompParameterArgument>(
            DiagCode::NotCompKnown, ast.exprs[args[i]].span);
        (void)index;
      }
    }
  }
}

// A formatting helper of the staged `fmt` package: recognized by the
// package its item is declared in, never by a user module (locals
// shadow the prelude first, and a user `write` is not staged).
bool Checker::is_core_fmt(const CheckedModule::FnSig* fn) const {
  if (!is_expanded_name(fn->name, FMT_EXPANDED_NAMES)) {
    return false;
  }
  return tree.is_staged_item("fmt", fn->item);
}

// A standard-output write of the staged `io` package: recognized by the
// package its item is declared in, like fmt's.
bool Checker::is_io_print(const CheckedModule::FnSig* fn) const {
  if (!is_expanded_name(fn->name, IO_EXPANDED_NAMES)) {
    return false;
  }
  return tree.is_staged_item("io", fn->item);
}

std::vector<bool> Checker::comp_param_flags(ast::ItemIdx item) const {
  std::vector<bool> flags;
  if (!item.is_valid()) {
    return flags;
  }
  const ast::ItemNode& node = ast.items[item];
  if (node.kind != ast::ItemKind::Fn) {
    return flags;
  }
  for (const ast::ItemFnParam& param : node.payload.get<ast::ItemFn>().params) {
    flags.push_back(param.is_comp);
  }
  return flags;
}

// Comp blocks verify their contents in-scope while checking;
// re-checking them afterwards would see popped scopes. Only
// non-block initializers need the post-check here.
bool Checker::comp_checked_in_scope(ast::ExprIdx init) const {
  return ast.exprs[init].kind == ast::ExprKind::Block &&
         ast.exprs[init].payload.get<ast::ExprBlock>().is_comp;
}

// A const item is a compile-time value by construction, so it is
// readable in comp evaluation; anything else with storage is not.
bool Checker::is_const_item(u32 module, ast::PathIdx path) const {
  const std::span<const ast::Ident> segments = ast.paths[path].segments;
  if (segments.size() != 1) {
    const CheckedModule::StaticInfo* info = modules[module].static_of(path);
    return info != nullptr && info->is_const && info->init.is_valid();
  }
  const CheckedModule::StaticInfo* info = analyzer::find_static(
      statics_index(), modules, tree, module, segments[0].name);
  if (info == nullptr) {
    // A use the block declares binds the const it names lexically, the
    // way it binds any value.
    if (const ScopedBinding* binding =
            find_scoped_import(segments[0].name, Namespace::Value)) {
      info = analyzer::find_static(statics_index(), modules, tree,
                                   binding->import.target_module,
                                   binding->import.member);
    }
  }
  return info != nullptr && info->is_const && info->init.is_valid();
}

ir::TypeIdx Checker::check_path_expr(u32 module,
                                     ast::ExprIdx expr,
                                     std::span<const ast::TypeIdx> type_args,
                                     ast::PathIdx path,
                                     const ir::TypeIdx* expected,
                                     diag::Span span) {
  PathValue resolved;
  if (!resolve_value_path(module, expr, path, type_args, {}, resolved)) {
    return error_type();
  }
  switch (resolved.kind) {
    case PathValue::Kind::Local:
    case PathValue::Kind::ValueParam:
    case PathValue::Kind::Static:
    case PathValue::Kind::AssociatedConst:
    case PathValue::Kind::UnitVariant: {
      if (resolved.kind == PathValue::Kind::AssociatedConst) {
        modules[module].record_associated_const_use(path,
                                                    resolved.associated_const);
      }
      if (resolved.kind == PathValue::Kind::Static && comp_eval_depth > 0 &&
          !is_const_item(module, path)) {
        const u32 index =
            bag.emit<i18n::Key::AnalyzerStaticReadInCompEvaluation>(
                DiagCode::InvalidComp, span);
        (void)index;
        return error_type();
      }
      if (resolved.kind == PathValue::Kind::UnitVariant) {
        ir::TypeIdx owner = resolved.type;
        if (is_error(owner)) {
          // Generic enum: the expectation selects the instantiation.
          const GenericInstance* instance =
              expected != nullptr ? generic_find(type_origin(*expected))
                                  : nullptr;
          if (instance == nullptr ||
              instance->nominal != nominal_index(resolved.enom)) {
            const u32 index = bag.emit<i18n::Key::AnalyzerCannotInferType>(
                DiagCode::InvalidOperation, span);
            (void)index;
            return error_type();
          }
          owner = *expected;
        }
        modules[module].variants.push_back(
            {path, owner, resolved.variant, cur_inst});
        if (expected != nullptr) {
          return unify(*expected, owner, span, "path");
        }
        return owner;
      }
      if (expected != nullptr) {
        return unify(*expected, resolved.type, span, "path");
      }
      return resolved.type;
    }
    case PathValue::Kind::Function: {
      // A named function in value position coerces to a closure
      // value: its code with a null environment. Intrinsics lower
      // through their own path and comp parameters ride
      // specializations, so both stay arguments-only here, as do
      // generic and associated functions until callable type
      // parameters land.
      const CheckedModule::FnSig* fn = resolved.function;
      // The value's type records no opt-in, so an unsafe function
      // cannot become one until unsafe function types say what they carry.
      if (fn->is_unsafe) {
        const u32 index = bag.emit<i18n::Key::AnalyzerUnsafeFunctionValue>(
            DiagCode::InvalidOperation, span, fn->name);
        (void)index;
        return error_type();
      }
      // A `comp fn` value outside comp evaluation is a deferred call
      // that compilation cannot produce.
      if (fn->is_comp && comp_eval_depth == 0) {
        check_comp_fn_call(fn, span);
        return error_type();
      }
      bool plain = fn->item.is_valid() &&
                   ast.items[fn->item].kind != ast::ItemKind::Intrinsic;
      for (bool flag : comp_param_flags(fn->item)) {
        plain = plain && !flag;
      }
      if (!plain) {
        const u32 index = bag.emit<i18n::Key::AnalyzerCalleeNeedsArguments>(
            DiagCode::InvalidOperation, span);
        (void)index;
        return error_type();
      }
      const bool extern_c = fn_item_is_extern_c(ast, fn->item);
      ir::TypeSeq seq;
      for (ir::TypeIdx param : fn->params) {
        seq.push(storage_copy(param));
      }
      const ir::TypeIdx closure_type = builder.func_type(
          seq.finish(), storage_copy(fn->ret),
          extern_c ? ir::CallingConvention::C : ir::CallingConvention::Alcy);
      const auto where = position_by_address_.find(fn);
      if (where != position_by_address_.end()) {
        CheckedModule& checked = modules[module];
        checked.closure_fns.push_back({expr, where->second.first,
                                       where->second.second, cur_inst,
                                       /*generic=*/false});
        checked.closure_fn_by_key.emplace(
            CheckedModule::closure_fn_key(expr, cur_inst),
            static_cast<u32>(checked.closure_fns.size() - 1));
      }
      if (expected != nullptr) {
        return unify(*expected, closure_type, span, "path");
      }
      return closure_type;
    }
    case PathValue::Kind::GenericFn: {
      // A generic function as a value: `f::<...>` names the
      // instantiation, and the value carries the instantiated
      // signature. Without a turbofish there is nothing to
      // instantiate.
      const ast::ExprPath& path = ast.exprs[expr].payload.get<ast::ExprPath>();
      const std::span<const ast::TypeIdx> explicit_args = path.type_args;
      if (explicit_args.empty()) {
        const u32 index =
            bag.emit<i18n::Key::AnalyzerGenericFnValueNeedsTurbofish>(
                DiagCode::InvalidOperation, span);
        (void)index;
        return error_type();
      }
      const CheckedModule::FnSig* fn =
          resolve_generic_fn(module, resolved.generic_item,
                             /*args=*/{}, explicit_args, span);
      if (fn == nullptr) {
        return error_type();
      }
      if (fn->is_unsafe) {
        const u32 index = bag.emit<i18n::Key::AnalyzerUnsafeFunctionValue>(
            DiagCode::InvalidOperation, span, fn->name);
        (void)index;
        return error_type();
      }
      if (fn->is_comp && comp_eval_depth == 0) {
        check_comp_fn_call(fn, span);
        return error_type();
      }
      bool plain = fn->item.is_valid() &&
                   ast.items[fn->item].kind != ast::ItemKind::Intrinsic;
      for (bool flag : comp_param_flags(fn->item)) {
        plain = plain && !flag;
      }
      if (!plain) {
        const u32 index = bag.emit<i18n::Key::AnalyzerCalleeNeedsArguments>(
            DiagCode::InvalidOperation, span);
        (void)index;
        return error_type();
      }
      const bool extern_c = fn_item_is_extern_c(ast, fn->item);
      if (!extern_c) {
        // A generic function carries no convention for its value: the
        // closure pair wants an instantiated body behind it, which the
        // instantiation cannot hand out. An `extern "C" fn` is the one
        // shape a generic body can present as a bare code pointer.
        const u32 index =
            bag.emit<i18n::Key::AnalyzerGenericFnValueNeedsExternC>(
                DiagCode::InvalidOperation, span, fn->name);
        (void)index;
        return error_type();
      }
      ir::TypeSeq seq;
      for (ir::TypeIdx param : fn->params) {
        seq.push(storage_copy(param));
      }
      const ir::TypeIdx closure_type = builder.func_type(
          seq.finish(), storage_copy(fn->ret), ir::CallingConvention::C);
      const auto where = position_by_address_.find(fn);
      if (where != position_by_address_.end()) {
        CheckedModule& checked = modules[module];
        checked.closure_fns.push_back({expr, where->second.first,
                                       where->second.second, cur_inst,
                                       /*generic=*/true});
        checked.closure_fn_by_key.emplace(
            CheckedModule::closure_fn_key(expr, cur_inst),
            static_cast<u32>(checked.closure_fns.size() - 1));
      }
      if (expected != nullptr) {
        return unify(*expected, closure_type, span, "path");
      }
      return closure_type;
    }
    case PathValue::Kind::AssocFunction:
    case PathValue::Kind::TupleVariant: {
      const u32 index = bag.emit<i18n::Key::AnalyzerCalleeNeedsArguments>(
          DiagCode::InvalidOperation, span);
      (void)index;
      return error_type();
    }
    case PathValue::Kind::Type: {
      const u32 index = bag.emit<i18n::Key::AnalyzerExpectedValueFoundType>(
          DiagCode::InvalidOperation, span);
      (void)index;
      return error_type();
    }
  }
}

// Verifies a literal format string against argument element types;
// other comp-known strings verify in lowering, which holds the bytes.
bool Checker::verify_fmt_literal(u32 module,
                                 ast::ExprIdx fmt_expr,
                                 diag::Span args_span,
                                 const std::vector<ir::TypeIdx>& elements,
                                 diag::Span span) {
  if (ast.exprs[fmt_expr].kind != ast::ExprKind::Literal) {
    return true;
  }
  const ast::Literal& literal =
      ast.literals[ast.exprs[fmt_expr].payload.get<ast::ExprLiteral>().value];
  if (literal.kind != ast::LiteralKind::String) {
    return true;
  }
  const FmtTemplate parsed =
      parse_format_string(unescape_format_string(literal.spelling));
  if (parsed.error != FmtError::None) {
    const u32 index = bag.emit<i18n::Key::AnalyzerInvalidFormatString>(
        DiagCode::InvalidOperation, ast.exprs[fmt_expr].span);
    (void)index;
    return false;
  }
  if (parsed.placeholders != elements.size()) {
    const u32 index = bag.emit<i18n::Key::AnalyzerFormatPlaceholderArity>(
        DiagCode::ArityError, ast.exprs[fmt_expr].span, parsed.placeholders,
        parsed.placeholders == 1 ? "" : "s", elements.size(),
        elements.size() == 1 ? "" : "s");
    (void)index;
    return false;
  }
  for (const FmtPiece& piece : parsed.pieces) {
    if (!piece.is_arg) {
      continue;
    }
    const ir::TypeIdx element = elements[piece.arg];
    const ir::TypeTag tag = tag_of(element);
    // A nominal argument formats through `fmt`'s `Display` spec when it
    // implements it; the recording pass in `check_fmt_write` is what
    // lowering reads.
    const bool by_impl = operator_dispatch_tag(tag);
    if (!is_formattable_tag(tag) &&
        !(by_impl && has_display(element, module))) {
      const u32 index = bag.emit<i18n::Key::CodegenArgumentNotFormattable>(
          DiagCode::InvalidOperation, args_span);
      (void)index;
      return false;
    }
    if (!fmt_piece_matches_argument(piece, tag)) {
      const u32 index = bag.emit<i18n::Key::AnalyzerFormatPrecisionNotFloat>(
          DiagCode::InvalidOperation, ast.exprs[fmt_expr].span);
      (void)index;
      return false;
    }
    // The `f` conversion is optional, and the lint asks for it: the
    // explicit spelling says what the piece formats without reading the
    // argument's type beside it.
    if (piece.precision != FMT_NO_PRECISION && !piece.explicit_float) {
      const std::string suggested =
          "{:." + std::to_string(piece.precision) + "f}";
      const u32 index = bag.emit<i18n::Key::AnalyzerFormatConversionExplicit>(
          DiagCode::FmtPrecisionImplicit, ast.exprs[fmt_expr].span, suggested);
      (void)index;
    }
  }
  (void)span;
  return true;
}

void Checker::record_fmt_display(u32 module,
                                 ast::ExprIdx arg,
                                 ir::TypeIdx element) {
  const ir::TypeTag tag = tag_of(element);
  // A type parameter formats through the `Display` bound its parameter
  // declares; the lookup resolves it the way a method call would.
  if (tag != ir::TypeTag::Struct && tag != ir::TypeTag::Enum &&
      tag != ir::TypeTag::Param) {
    return;
  }
  const u32 spec = fmt_spec("Display");
  if (spec == U32_MAX) {
    return;
  }
  const CheckedModule::MethodInfo* method = lookup_method(
      element, "display", module, ast.exprs[arg].span, true, spec);
  if (method != nullptr) {
    record_display_call(module, arg, method);
  }
}

// Checks a core `fmt::write` call like the print intrinsics:
// shapes here, literal content in lowering (which holds the bytes).
ir::TypeIdx Checker::check_fmt_write(u32 module,
                                     ast::ExprIdx expr,
                                     const ir::TypeIdx* expected,
                                     const CheckedModule::FnSig* fn) {
  const ast::ExprNode& node = ast.exprs[expr];
  const std::span<const ast::ExprIdx> args =
      node.payload.get<ast::ExprCall>().args;
  const diag::Span span = node.span;
  if (comp_eval_depth > 0) {
    const u32 index = bag.emit<i18n::Key::AnalyzerWriteInCompEvaluation>(
        DiagCode::InvalidComp, span);
    (void)index;
    return error_type();
  }
  if (args.size() < 2) {
    const u32 index = bag.emit<i18n::Key::AnalyzerWriteArity>(
        DiagCode::ArityError, span, args.size());
    (void)index;
    return error_type();
  }
  const ir::TypeIdx str = builder.primitive(ir::TypeTag::Str);
  const ir::TypeIdx fmt_type = check_expr(module, args[0], &str);
  unify(str, fmt_type, ast.exprs[args[0]].span, "format string");
  if (!expr_comp_known(module, args[0])) {
    const u32 index = bag.emit<i18n::Key::AnalyzerFormatStringNotCompKnown>(
        DiagCode::NotCompKnown, ast.exprs[args[0]].span);
    (void)index;
    return error_type();
  }
  const ir::TypeIdx buf_type = check_expr(module, args[1], nullptr);
  bool buf_ok = false;
  if (!is_error(buf_type) && tag_of(buf_type) == ir::TypeTag::MutRef) {
    const ir::TypeIdx pointee =
        builder.ref_types()[builder.types()[buf_type].as_ref()].pointee;
    if (tag_of(pointee) == ir::TypeTag::Array) {
      const ir::ArrayType shape =
          builder.array_types()[builder.types()[pointee].as_array()];
      buf_ok = tag_of(shape.element) == ir::TypeTag::U8;
    }
  }
  if (!buf_ok) {
    const u32 index = bag.emit<i18n::Key::AnalyzerBufferNotMutableSlice>(
        DiagCode::TypeMismatch, ast.exprs[args[1]].span);
    (void)index;
    return error_type();
  }
  // Every argument after the buffer is a format argument; they are the
  // tuple the expansion builds. A nominal argument formats
  // through `Display`, and the call is recorded on the argument so
  // lowering can reach it.
  std::vector<ir::TypeIdx> elements;
  elements.reserve(args.size() - 2);
  for (usize i = 2; i < args.size(); ++i) {
    const ir::TypeIdx element = check_expr(module, args[i], nullptr);
    if (is_error(element)) {
      continue;
    }
    record_fmt_display(module, args[i], element);
    elements.push_back(element);
  }
  if (!verify_fmt_literal(module, args[0], span, elements, span)) {
    return error_type();
  }
  record_call(module, node.payload.get<ast::ExprCall>().callee, fn);
  NominalEntry* outcome = find_nominal_in_scope(module, "WriteOutcome");
  if (outcome == nullptr) {
    const u32 index = bag.emit<i18n::Key::AnalyzerWriteOutcomeNotInScope>(
        DiagCode::UnknownType, span);
    (void)index;
    return error_type();
  }
  const ir::TypeIdx result = intern_nominal(*outcome);
  if (expected != nullptr) {
    return unify(*expected, result, span, "call");
  }
  return result;
}

// Checks a core `format` call: like `write` without the buffer.
ir::TypeIdx Checker::check_fmt_format(u32 module,
                                      ast::ExprIdx expr,
                                      const ir::TypeIdx* expected,
                                      const CheckedModule::FnSig* fn) {
  const ast::ExprNode& node = ast.exprs[expr];
  const std::span<const ast::ExprIdx> args =
      node.payload.get<ast::ExprCall>().args;
  const diag::Span span = node.span;
  if (comp_eval_depth > 0) {
    const u32 index = bag.emit<i18n::Key::AnalyzerFormatInCompEvaluation>(
        DiagCode::InvalidComp, span);
    (void)index;
    return error_type();
  }
  if (args.size() < 1) {
    const u32 index = bag.emit<i18n::Key::AnalyzerFormatArity>(
        DiagCode::ArityError, span, args.size());
    (void)index;
    return error_type();
  }
  const ir::TypeIdx str = builder.primitive(ir::TypeTag::Str);
  const ir::TypeIdx fmt_type = check_expr(module, args[0], &str);
  unify(str, fmt_type, ast.exprs[args[0]].span, "format string");
  if (!expr_comp_known(module, args[0])) {
    const u32 index = bag.emit<i18n::Key::AnalyzerFormatStringNotCompKnown>(
        DiagCode::NotCompKnown, ast.exprs[args[0]].span);
    (void)index;
    return error_type();
  }
  // Every argument after the format string is a format argument; they
  // are the tuple the expansion builds.
  std::vector<ir::TypeIdx> elements;
  elements.reserve(args.size() - 1);
  for (usize i = 1; i < args.size(); ++i) {
    const ir::TypeIdx element = check_expr(module, args[i], nullptr);
    if (is_error(element)) {
      continue;
    }
    record_fmt_display(module, args[i], element);
    elements.push_back(element);
  }
  if (!verify_fmt_literal(module, args[0], span, elements, span)) {
    return error_type();
  }
  record_call(module, node.payload.get<ast::ExprCall>().callee, fn);
  NominalEntry* string_type = find_nominal_in_scope(module, "String");
  if (string_type == nullptr) {
    const u32 index = bag.emit<i18n::Key::AnalyzerStringNotInScope>(
        DiagCode::UnknownType, span);
    (void)index;
    return error_type();
  }
  // The result is the default allocator's String: the declaration's
  // defaults name the instantiation, resolved where the declaration
  // lives, which is what keeps a generic String's fields from being
  // read as the bare template.
  const u32 nominal = static_cast<u32>(string_type - nominals.data());
  const std::span<const ast::GenericParam> string_params =
      nominal_params(*string_type);
  std::vector<ir::TypeIdx> string_args;
  if (!fill_default_arguments(string_type->module, string_params,
                              string_args)) {
    return error_type();
  }
  const ir::TypeIdx result =
      string_args.empty() ? intern_nominal(*string_type)
                          : instantiate_generic(nominal, string_args, span);
  if (expected != nullptr) {
    return unify(*expected, result, span, "call");
  }
  return result;
}

// Checks an `io::print` or `io::println` call: the shape of
// `fmt::format` without a result. Literal content verifies in lowering,
// which holds the bytes.
ir::TypeIdx Checker::check_io_print(u32 module,
                                    ast::ExprIdx expr,
                                    const ir::TypeIdx* expected,
                                    const CheckedModule::FnSig* fn) {
  const ast::ExprNode& node = ast.exprs[expr];
  const std::span<const ast::ExprIdx> args =
      node.payload.get<ast::ExprCall>().args;
  const diag::Span span = node.span;
  if (comp_eval_depth > 0) {
    const u32 index = bag.emit<i18n::Key::AnalyzerPrintInCompEvaluation>(
        DiagCode::InvalidComp, span, fn->name);
    (void)index;
    return error_type();
  }
  if (args.empty()) {
    const u32 index = bag.emit<i18n::Key::AnalyzerPrintArity>(
        DiagCode::ArityError, span, fn->name, args.size());
    (void)index;
    return error_type();
  }
  const ir::TypeIdx str = builder.primitive(ir::TypeTag::Str);
  const ir::TypeIdx fmt_type = check_expr(module, args[0], &str);
  unify(str, fmt_type, ast.exprs[args[0]].span, "format string");
  if (!expr_comp_known(module, args[0])) {
    const u32 index = bag.emit<i18n::Key::AnalyzerFormatStringNotCompKnown>(
        DiagCode::NotCompKnown, ast.exprs[args[0]].span);
    (void)index;
    return error_type();
  }
  std::vector<ir::TypeIdx> elements;
  elements.reserve(args.size() - 1);
  for (usize i = 1; i < args.size(); ++i) {
    const ir::TypeIdx element = check_expr(module, args[i], nullptr);
    if (is_error(element)) {
      continue;
    }
    record_fmt_display(module, args[i], element);
    elements.push_back(element);
  }
  if (!verify_fmt_literal(module, args[0], span, elements, span)) {
    return error_type();
  }
  record_call(module, node.payload.get<ast::ExprCall>().callee, fn);
  const ir::TypeIdx unit = builder.primitive(ir::TypeTag::Void);
  if (expected != nullptr) {
    return unify(*expected, unit, span, "call");
  }
  return unit;
}

// A closure literal: parameters bind from annotations or the
// expected function type, a non-empty capture list is refused
// until captures land, and the body checks as a function body
// with its own scope and return slot. The value's type is the
// signature they make.
ir::TypeIdx Checker::check_closure(u32 module,
                                   ast::ExprIdx expr,
                                   const ir::TypeIdx* expected) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprClosure& closure = node.payload.get<ast::ExprClosure>();
  // The expectation's signature, copied out before resolving
  // anything: interning below may move the tables it borrows.
  std::vector<ir::TypeIdx> expected_params;
  ir::TypeIdx expected_ret = error_type();
  bool has_expected_sig = false;
  if (expected != nullptr && !is_error(*expected) &&
      tag_of(*expected) == ir::TypeTag::Func) {
    const ir::FuncType& sig =
        builder.func_types()[builder.types()[*expected].as_func()];
    for (ir::TypeIdx param : sig.params) {
      expected_params.push_back(param);
    }
    expected_ret = sig.ret;
    has_expected_sig = true;
  }
  // Captures, checked before the closure's own scope opens: a name
  // here can only be an outer one. The list declares the modes, so
  // there is nothing to infer; the checks are that each name exists
  // where the closure is written, that the mode is available, and
  // that the body leaves no declared capture unused.
  std::vector<CaptureEntry> entries;
  entries.reserve(closure.captures.size());
  // The scope the closure body may see: inside an enclosing closure,
  // only that closure's bindings, its captures, and what is visible
  // there in turn.
  const usize visible_from = closureTables_.closure_bounds.empty()
                                 ? 0
                                 : closureTables_.closure_bounds.back().scope;
  for (const ast::Capture& capture : closure.captures) {
    const std::string_view name = capture.name.name;
    bool duplicate = false;
    for (const CaptureEntry& prior : entries) {
      if (prior.name == name) {
        duplicate = true;
        break;
      }
    }
    if (duplicate) {
      const u32 index = bag.emit<i18n::Key::AnalyzerCaptureDuplicate>(
          DiagCode::InvalidCapture, capture.name.span, name);
      (void)index;
      continue;
    }
    const Local* local = lookup_local(name);
    if (local == nullptr || scope_of(name) < visible_from) {
      // Not a local at all, or one an enclosing closure does not
      // capture: the env of this closure is built inside that
      // closure, so the name must be captured level by level.
      const bool nested = local != nullptr;
      const u32 index =
          nested ? bag.emit<i18n::Key::AnalyzerCaptureNotVisible>(
                       DiagCode::InvalidCapture, capture.name.span, name)
                 : [&] {
                     // The bindings in scope are the names a
                     // typo could have meant.
                     std::vector<std::string_view> candidates;
                     for (const LocalScope& scope : scopes) {
                       for (usize i = 0; i < scope.size(); ++i) {
                         candidates.push_back(scope[i].name);
                       }
                     }
                     return diag::emit_did_you_mean<
                         i18n::Key::AnalyzerCaptureUnknown,
                         i18n::Key::AnalyzerDidYouMean>(
                         bag, DiagCode::InvalidCapture, capture.name.span,
                         text::best_match(name, candidates), capture.name.span,
                         name);
                   }();
      (void)index;
      continue;
    }
    if (local->comp_known) {
      const u32 index = bag.emit<i18n::Key::AnalyzerCaptureCompBinding>(
          DiagCode::InvalidCapture, capture.name.span, name);
      (void)index;
      continue;
    }
    if (capture.mode == ast::CaptureMode::Mut && !local->is_mut) {
      const u32 index = bag.emit<i18n::Key::AnalyzerCaptureNeedsMut>(
          DiagCode::InvalidCapture, capture.name.span, name);
      (void)index;
    }
    // A name the enclosing closure binds is a use of its capture:
    // the inner environment is built from the outer one.
    if (!closureTables_.closure_bounds.empty() &&
        local->capture != NO_CAPTURE &&
        local->capture < closureTables_.closure_bounds.back().captures.size()) {
      closureTables_.closure_bounds.back().captures[local->capture].used = true;
    }
    entries.push_back({.name = name,
                       .mode = capture.mode,
                       .type = local->type,
                       .span = capture.name.span,
                       .own_fn = local->own_fn});
  }
  // Parameter types: annotations first, expectation second, and
  // an annotation request when neither names one.
  std::vector<ir::TypeIdx> param_types;
  param_types.reserve(closure.params.size());
  bool params_ok = true;
  if (has_expected_sig && expected_params.size() != closure.params.size()) {
    const u32 index = bag.emit<i18n::Key::AnalyzerClosureArityMismatch>(
        DiagCode::ArityMismatch, node.span, expected_params.size(),
        expected_params.size() == 1 ? "" : "s", closure.params.size());
    (void)index;
    params_ok = false;
  }
  for (usize i = 0; i < closure.params.size(); ++i) {
    const ast::ClosureParam& param = closure.params[i];
    if (param.type.is_valid()) {
      param_types.push_back(resolve_type(module, param.type, nullptr));
    } else if (params_ok && has_expected_sig) {
      param_types.push_back(expected_params[i]);
    } else {
      const u32 index =
          bag.emit<i18n::Key::AnalyzerClosureParamNeedsAnnotation>(
              DiagCode::InvalidOperation, param.name.span, param.name.name);
      (void)index;
      param_types.push_back(error_type());
    }
  }
  // The body checks as a function body: its own scope and return
  // slot, with loops reset so `break` cannot cross the boundary.
  // `ret` targets the closure, which is why the slot is saved. An
  // erroneous slot takes the first return it sees, so returns meet
  // the trailing value below; a named expectation anchors both.
  const bool saved_in_fn = in_fn;
  const u32 saved_loop = loop_depth;
  const ir::TypeIdx saved_ret = fn_ret;
  const diag::Span saved_ret_span = fn_ret_span;
  in_fn = true;
  loop_depth = 0;
  fn_ret = has_expected_sig ? expected_ret : error_type();
  fn_ret_span = {};
  scopes.emplace_back();
  // Capture bindings first, so a parameter of the same name shadows
  // them and the capture is reported unused, which is what a list
  // entry the body cannot reach means. A `&` capture reads; the
  // other modes own their place in the environment and may write it.
  for (usize i = 0; i < entries.size(); ++i) {
    const CaptureEntry& entry = entries[i];
    Local local(entry.name, entry.type, entry.mode != ast::CaptureMode::Shared);
    local.own_fn = entry.own_fn;
    local.capture = static_cast<u32>(i);
    local.span = entry.span;
    scopes.back().push_back(local);
  }
  for (usize i = 0; i < closure.params.size(); ++i) {
    const ast::ClosureParam& param = closure.params[i];
    if (param.is_wildcard) {
      continue;
    }
    Local local(param.name.name, param_types[i], param.is_mut);
    local.span = param.name.span;
    scopes.back().push_back(local);
  }
  closureTables_.closure_bounds.push_back(
      {scopes.size() - 1, std::move(entries)});
  const ir::TypeIdx* body_expected = has_expected_sig ? &expected_ret : nullptr;
  const ir::TypeIdx body_type = check_expr(module, closure.body, body_expected);
  const ir::TypeIdx ret = has_expected_sig
                              ? expected_ret
                              : unify(fn_ret, body_type, node.span, "closure");
  std::vector<CaptureEntry> declared =
      std::move(closureTables_.closure_bounds.back().captures);
  closureTables_.closure_bounds.pop_back();
  scopes.pop_back();
  in_fn = saved_in_fn;
  loop_depth = saved_loop;
  fn_ret = saved_ret;
  fn_ret_span = saved_ret_span;
  for (const CaptureEntry& entry : declared) {
    if (!entry.used) {
      const u32 index = bag.emit<i18n::Key::AnalyzerCaptureUnused>(
          DiagCode::InvalidCapture, entry.span, entry.name);
      (void)index;
    }
  }
  ir::TypeSeq seq;
  for (ir::TypeIdx param : param_types) {
    seq.push(storage_copy(param));
  }
  const ir::TypeIdx closure_type =
      builder.func_type(seq.finish(), storage_copy(ret));
  // The literal's own type is the nominal whose one field is the
  // environment; a context that wants a bare function type gets the
  // view, which lowering builds as a borrow of the value.
  // A literal checked twice keeps the type it interned first.
  ir::TypeIdx self_type = ir::TypeIdx::invalid();
  for (const CheckedModule::ClosureLit& prior : modules[module].closures) {
    if (prior.expr.idx == expr.idx && prior.inst == cur_inst) {
      self_type = prior.self_type;
      break;
    }
  }
  const bool fresh = !self_type.is_valid();
  if (fresh) {
    self_type = intern_closure(closure_env_type(declared));
    ClosureSig sig;
    sig.self_type = self_type;
    for (ir::TypeIdx param : param_types) {
      sig.params.push_back(storage_copy(param));
    }
    sig.ret = storage_copy(ret);
    sig.ordinal = static_cast<u32>(closureTables_.closure_sigs.size()) + 1;
    closureTables_.closure_sigs.push_back(std::move(sig));
  }
  CheckedModule::ClosureLit lit{expr,     {},        ret,          closure.body,
                                cur_inst, self_type, closure_type, {}};
  for (usize i = 0; i < closure.params.size(); ++i) {
    const ast::ClosureParam& param = closure.params[i];
    if (param.is_wildcard) {
      continue;
    }
    lit.params.push_back(
        {param.name.name, param_types[i], param.is_mut, static_cast<u32>(i)});
  }
  for (const CaptureEntry& entry : declared) {
    lit.captures.push_back({entry.name, entry.mode, entry.type});
  }
  lit.self_type = self_type;
  lit.func_type = closure_type;
  if (fresh) {
    CheckedModule& checked = modules[module];
    checked.closures.push_back(std::move(lit));
    checked.closure_by_key.emplace(
        CheckedModule::closure_key(expr, cur_inst),
        static_cast<u32>(checked.closures.size() - 1));
  }
  if (expected != nullptr) {
    if (types_equal(*expected, self_type)) {
      return self_type;
    }
    return unify(*expected, closure_type, node.span, "closure");
  }
  return self_type;
}

// A call through a value whose type is a type parameter :
// the `Fn` bound the parameter declares provides `call`, its `args`
// parameter is the arguments as one tuple, and the call spells them
// out. The definition-site check's records key PARAM_INST.
ir::TypeIdx Checker::check_param_call(u32 module,
                                      ast::ExprIdx expr,
                                      ast::ExprIdx callee,
                                      ir::TypeIdx param,
                                      const ir::TypeIdx* expected) {
  const ast::ExprNode& node = ast.exprs[expr];
  const std::span<const ast::ExprIdx> args =
      node.payload.get<ast::ExprCall>().args;
  const u32 spec = fn_spec();
  const CheckedModule::MethodInfo* method =
      spec == U32_MAX ? nullptr
                      : lookup_param_method(param, "call", module, node.span,
                                            true, spec, {});
  if (method == nullptr || method->params.size() != 2) {
    // The parameter's bounds do not provide a call: the call is what
    // reports it, since an operator or a `for` head stays silent for
    // its own capability's sake.
    const u32 index = bag.emit<i18n::Key::AnalyzerNotCallable>(
        DiagCode::InvalidOperation, node.span);
    (void)index;
    for (ast::ExprIdx arg : args) {
      check_expr(module, arg, nullptr);
    }
    return error_type();
  }
  // The declared signature is `call(self: &Self, args: P) -> R`: the
  // parameters are one tuple, a single non-tuple value is the one
  // parameter, and `()` is none.
  std::vector<ir::TypeIdx> params;
  const ir::TypeIdx declared = method->params[1];
  const ir::TypeTag declared_tag = tag_of(declared);
  if (declared_tag == ir::TypeTag::Tuple) {
    const ir::TupleType tuple =
        builder.tuple_types()[builder.types()[declared.idx].as_tuple()];
    params.reserve(tuple.elements.size());
    for (ir::TypeIdx element : tuple.elements) {
      params.push_back(element);
    }
  } else if (declared_tag != ir::TypeTag::Void) {
    params.push_back(declared);
  }
  std::string_view what = "closure";
  if (ast.exprs[callee].kind == ast::ExprKind::Path) {
    const ast::Path& path =
        ast.paths[ast.exprs[callee].payload.get<ast::ExprPath>().idx];
    if (path.segments.size() == 1) {
      what = path.segments[0].name;
    }
  }
  const ir::TypeIdx ret = method->ret;
  check_call_args(module, args, params, {}, node.span, what, false);
  if (args.size() != params.size()) {
    return error_type();
  }
  if (expected != nullptr) {
    return unify(*expected, ret, node.span, "call");
  }
  return ret;
}

// A call through a function value: arity and argument types unify
// against the signature, and the call records for lowering, which
// emits it indirectly.
ir::TypeIdx Checker::check_indirect_call(u32 module,
                                         ast::ExprIdx expr,
                                         ast::ExprIdx callee,
                                         const ir::FuncType& sig,
                                         const ir::TypeIdx* expected) {
  const ast::ExprNode& node = ast.exprs[expr];
  const std::span<const ast::ExprIdx> args =
      node.payload.get<ast::ExprCall>().args;
  const diag::Span span = node.span;
  // Copied out before checking anything: argument checking
  // interns types and may move the tables the signature borrows.
  std::vector<ir::TypeIdx> params;
  params.reserve(sig.params.size());
  for (ir::TypeIdx param : sig.params) {
    params.push_back(param);
  }
  const ir::TypeIdx ret = sig.ret;
  // The diagnostics name the callee when it is a plain local, and
  // the shape otherwise.
  std::string_view what = "closure";
  if (ast.exprs[callee].kind == ast::ExprKind::Path) {
    const ast::Path& path =
        ast.paths[ast.exprs[callee].payload.get<ast::ExprPath>().idx];
    if (path.segments.size() == 1) {
      what = path.segments[0].name;
    }
  }
  if (sig.convention == ir::CallingConvention::C) {
    // The callee is reached through a C ABI boundary; whoever handed
    // the pointer over carries the contract, and calling it is an
    // operation the opt-in covers, like calling a declaration.
    require_unsafe(span, "calling through a C function pointer");
  }
  check_call_args(module, args, params, {}, span, what, false);
  if (args.size() != params.size()) {
    return error_type();
  }
  CheckedModule& checked = modules[module];
  checked.indirect_calls.push_back({callee, cur_inst});
  checked.indirect_call_by_key.emplace(
      CheckedModule::indirect_call_key(callee, cur_inst),
      static_cast<u32>(checked.indirect_calls.size() - 1));
  if (expected != nullptr) {
    return unify(*expected, ret, span, "call");
  }
  return ret;
}

// Calling an unsafe function is an operation the opt-in covers: the call
// site must be inside an `unsafe { ... }` block, and an unsafe
// function's own body is not one implicitly.
void Checker::check_unsafe_call(const CheckedModule::FnSig* fn,
                                diag::Span span) {
  if (fn == nullptr || !fn->is_unsafe || unsafe_depth > 0) {
    return;
  }
  const u32 index = bag.emit<i18n::Key::AnalyzerUnsafeCall>(
      DiagCode::UnsafeOperation, span, fn->name);
  (void)index;
}

void Checker::check_comp_fn_call(const CheckedModule::FnSig* fn,
                                 diag::Span span) {
  if (fn == nullptr || !fn->is_comp || comp_eval_depth > 0) {
    return;
  }
  const u32 index = bag.emit<i18n::Key::AnalyzerCompFunctionOutsideComp>(
      DiagCode::InvalidOperation, span, fn->name);
  (void)index;
}

// An operation other than a call that the opt-in covers. The message
// names the operation, so the diagnostic reads without the site.
void Checker::require_unsafe(diag::Span span, std::string_view what) {
  if (unsafe_depth > 0) {
    return;
  }
  const u32 index = bag.emit<i18n::Key::AnalyzerUnsafeOperation>(
      DiagCode::UnsafeOperation, span, what);
  (void)index;
}

// Calls through a resolved callee path: free and associated
// functions, tuple variant constructors, and the `print` intrinsic.
ir::TypeIdx Checker::check_call(u32 module,
                                ast::ExprIdx expr,
                                const ir::TypeIdx* expected) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprIdx callee = node.payload.get<ast::ExprCall>().callee;
  const std::span<const ast::ExprIdx> args =
      node.payload.get<ast::ExprCall>().args;
  const diag::Span span = node.span;
  if (ast.exprs[callee].kind != ast::ExprKind::Path) {
    // A closure literal in callee position calls through its value;
    // anything else is not callable.
    const ir::TypeIdx callee_type = check_expr(module, callee, nullptr);
    if (is_error(callee_type)) {
      return error_type();
    }
    if (tag_of(callee_type) == ir::TypeTag::Func) {
      const ir::FuncType& sig =
          builder.func_types()[builder.types()[callee_type].as_func()];
      return check_indirect_call(module, expr, callee, sig, expected);
    }
    // A closure value calls through the signature its nominal carries:
    // the shape is the function type the literal's own would have been,
    // and interning it again answers that same type.
    if (const ClosureSig* closure = closure_sig_of_type(callee_type);
        closure != nullptr) {
      ir::TypeSeq shape_params;
      for (ir::TypeIdx param : closure->params) {
        shape_params.push(param);
      }
      const ir::TypeIdx shape =
          builder.func_type(shape_params.finish(), closure->ret);
      const ir::FuncType& sig =
          builder.func_types()[builder.types()[shape].as_func()];
      return check_indirect_call(module, expr, callee, sig, expected);
    }
    const u32 index = bag.emit<i18n::Key::AnalyzerCallNonPath>(
        DiagCode::InvalidOperation, ast.exprs[callee].span);
    (void)index;
    for (ast::ExprIdx arg : args) {
      check_expr(module, arg, nullptr);
    }
    return error_type();
  }
  // No fallback for `print`, `println`, or `panic`: an unresolved name
  // is an error like any other, so every name in scope traces to a
  // manifest entry. `panic` comes from core and the writes from io
  // whenever those are selected, and the missing-dependency hint names
  // the package when they are not.
  const ast::PathIdx path = ast.exprs[callee].payload.get<ast::ExprPath>().idx;
  PathValue resolved;
  if (!resolve_value_path(
          module, callee, path,
          ast.exprs[callee].payload.get<ast::ExprPath>().type_args, args,
          resolved)) {
    for (ast::ExprIdx arg : args) {
      check_expr(module, arg, nullptr);
    }
    return error_type();
  }
  if (resolved.kind == PathValue::Kind::GenericFn) {
    const ast::ExprCall& call = node.payload.get<ast::ExprCall>();
    const u64 key = call_resolution_key(expr.idx, cur_inst);
    const CheckedModule::FnSig* fn = nullptr;
    const auto found = call_resolutions_.find(key);
    if (found != call_resolutions_.end()) {
      fn = found->second;
    }
    if (fn == nullptr) {
      fn = resolve_generic_fn(module, resolved.generic_item, call.args,
                              call.type_args, span);
      if (fn != nullptr) {
        call_resolutions_.insert_or_assign(key, fn);
      }
    }
    if (fn == nullptr) {
      for (ast::ExprIdx arg : call.args) {
        check_expr(module, arg, nullptr);
      }
      return error_type();
    }
    check_unsafe_call(fn, span);
    check_comp_fn_call(fn, span);
    record_call(module, callee, fn);
    check_call_args(module, call.args, fn->params, comp_param_flags(fn->item),
                    span, fn->name, false, fn->is_variadic,
                    fn->variadic_element, param_spans_of(fn->item));
    if (expected != nullptr) {
      return unify(*expected, fn->ret, span, "call");
    }
    return fn->ret;
  }
  if (resolved.kind == PathValue::Kind::Function) {
    const CheckedModule::FnSig* fn = resolved.function;
    if (is_core_fmt(fn)) {
      if (fn->name == "format") {
        return check_fmt_format(module, expr, expected, fn);
      }
      return check_fmt_write(module, expr, expected, fn);
    }
    if (is_io_print(fn)) {
      return check_io_print(module, expr, expected, fn);
    }
    check_unsafe_call(fn, span);
    check_comp_fn_call(fn, span);
    record_call(module, callee, fn);
    // A call inside a prechecked body reaches a callee whose body the
    // evaluator will interpret too, so type it before the sweep would.
    if (prechecking_fn_ > 0) {
      precheck_fn_body(*fn);
    }
    check_call_args(module, args, fn->params, comp_param_flags(fn->item), span,
                    fn->name, false, fn->is_variadic, fn->variadic_element,
                    param_spans_of(fn->item));
    if (expected != nullptr) {
      return unify(*expected, fn->ret, span, "call");
    }
    return fn->ret;
  }
  if (resolved.kind == PathValue::Kind::AssocFunction) {
    const CheckedModule::MethodInfo* method = resolved.method;
    record_call(module, callee, method);
    // An associated function reached from comp evaluation needs its
    // body typed the same way a method's is.
    if (comp_eval_depth > 0 || prechecking_fn_ > 0) {
      precheck_called_method(*method);
    }
    // Associated functions take no receiver; params map 1:1.
    check_call_args(module, args, method->params,
                    comp_param_flags(method->item), span, method->name, false,
                    false, ir::TypeIdx(base::INVALID_IDX),
                    param_spans_of(method->item));
    if (expected != nullptr) {
      return unify(*expected, method->ret, span, "call");
    }
    return method->ret;
  }
  if (resolved.kind == PathValue::Kind::TupleVariant) {
    ir::TypeIdx enum_type = resolved.type;
    std::vector<ir::TypeIdx> payloads;
    if (!is_error(enum_type)) {
      // The owner's turbofish may have named a generic instance, whose
      // payloads resolve under its bindings.
      const GenericInstance* instance = generic_find(type_origin(enum_type));
      if (instance != nullptr) {
        const GenericScope kept = push_generic_scope(*instance);
        payloads = variant_payloads(resolved, enum_type, span);
        pop_generic_scope(kept);
      } else {
        payloads = variant_payloads(resolved, enum_type, span);
      }
    } else {
      // Generic enum: the expectation selects the instantiation. With
      // no expectation, a payload whose declared type is exactly a type
      // parameter binds that parameter to the argument's type.
      const u32 nominal = nominal_index(resolved.enom);
      const GenericInstance* instance =
          expected != nullptr ? generic_find(type_origin(*expected)) : nullptr;
      if (instance == nullptr || instance->nominal != nominal) {
        instance = infer_from_payload_args(module, nominal, resolved, args);
      }
      if (instance == nullptr) {
        const u32 index = bag.emit<i18n::Key::AnalyzerCannotInferType>(
            DiagCode::InvalidOperation, span);
        (void)index;
        for (ast::ExprIdx arg : args) {
          check_expr(module, arg, nullptr);
        }
        return error_type();
      }
      const GenericScope kept = push_generic_scope(*instance);
      payloads = variant_payloads(resolved, instance->type, span);
      pop_generic_scope(kept);
      enum_type = instance->type;
    }
    modules[module].variants.push_back(
        {path, enum_type, resolved.variant, cur_inst});
    if (args.size() != payloads.size()) {
      const u32 index = bag.emit<i18n::Key::AnalyzerVariantCallArity>(
          DiagCode::ArityError, span, payloads.size(),
          payloads.size() == 1 ? "" : "s", args.size());
      (void)index;
      for (ast::ExprIdx arg : args) {
        check_expr(module, arg, nullptr);
      }
      return error_type();
    }
    for (usize i = 0; i < args.size(); ++i) {
      const ir::TypeIdx actual = check_expr(module, args[i], &payloads[i]);
      unify(payloads[i], actual, ast.exprs[args[i]].span, "variant argument");
      if (comp_eval_depth > 0 && !comp_checked_in_scope(args[i]) &&
          !expr_comp_known(module, args[i])) {
        const u32 index = bag.emit<i18n::Key::AnalyzerCompArgument>(
            DiagCode::NotCompKnown, ast.exprs[args[i]].span);
        (void)index;
      }
    }
    if (expected != nullptr) {
      return unify(*expected, enum_type, span, "call");
    }
    return enum_type;
  }
  // A local or static holding a function value calls through it; one
  // holding a closure value calls through the signature its nominal
  // carries. Anything else of non-function type is not callable.
  if (resolved.kind == PathValue::Kind::Local ||
      resolved.kind == PathValue::Kind::Static) {
    // An error callee propagates without a second report: the value's
    // own check said why it is not a function.
    if (is_error(resolved.type)) {
      for (ast::ExprIdx arg : args) {
        check_expr(module, arg, nullptr);
      }
      return error_type();
    }
    if (tag_of(resolved.type) == ir::TypeTag::Func) {
      const ir::FuncType& sig =
          builder.func_types()[builder.types()[resolved.type].as_func()];
      return check_indirect_call(module, expr, callee, sig, expected);
    }
    if (tag_of(resolved.type) == ir::TypeTag::Param) {
      return check_param_call(module, expr, callee, resolved.type, expected);
    }
    if (const ClosureSig* closure = closure_sig_of_type(resolved.type);
        closure != nullptr) {
      ir::TypeSeq shape_params;
      for (ir::TypeIdx param : closure->params) {
        shape_params.push(param);
      }
      const ir::TypeIdx shape =
          builder.func_type(shape_params.finish(), closure->ret);
      const ir::FuncType& sig =
          builder.func_types()[builder.types()[shape].as_func()];
      return check_indirect_call(module, expr, callee, sig, expected);
    }
  }
  const u32 index = bag.emit<i18n::Key::AnalyzerNotCallable>(
      DiagCode::InvalidOperation, span);
  (void)index;
  for (ast::ExprIdx arg : args) {
    check_expr(module, arg, nullptr);
  }
  return error_type();
}

ir::TypeIdx Checker::check_method_call(u32 module,
                                       ast::ExprIdx expr,
                                       const ir::TypeIdx* expected) {
  const ast::ExprNode& node = ast.exprs[expr];
  ir::TypeIdx receiver = check_expr(
      module, node.payload.get<ast::ExprMethodCall>().receiver, nullptr);
  if (is_error(receiver)) {
    for (ast::ExprIdx arg : node.payload.get<ast::ExprMethodCall>().args) {
      check_expr(module, arg, nullptr);
    }
    return error_type();
  }
  // A field's type is a storage copy of its declaration while the
  // method entry is keyed on the declared type, so look through the
  // copy. A reference to a field carries the copy as its pointee, so
  // the pointee needs the same look-through. Values without one pass
  // through unchanged.
  receiver = type_origin(receiver);
  const ir::TypeTag receiver_tag = tag_of(receiver);
  if (receiver_tag == ir::TypeTag::Ref || receiver_tag == ir::TypeTag::MutRef) {
    const ir::TypeIdx pointee =
        builder.ref_types()[builder.types()[receiver].as_ref()].pointee;
    const ir::TypeIdx canonical = type_origin(pointee);
    if (canonical.idx != pointee.idx) {
      receiver = builder.reference_type(canonical,
                                        receiver_tag == ir::TypeTag::MutRef);
    }
  }
  const std::string_view name =
      node.payload.get<ast::ExprMethodCall>().name.name;
  const diag::Span span = node.span;
  // `args.len()` on a `comp fn` variadic slot is shape access, not a
  // method call: it yields a comp-known count of collected arguments.
  if (name == "len" && node.payload.get<ast::ExprMethodCall>().args.empty() &&
      receiver.idx == variadic_shape_type().idx) {
    return builder.primitive(ir::TypeTag::Usize);
  }
  ir::TypeIdx nominal = receiver;
  const ir::TypeTag tag = tag_of(receiver);
  if (tag == ir::TypeTag::Ref || tag == ir::TypeTag::MutRef) {
    nominal = builder.ref_types()[builder.types()[receiver].as_ref()].pointee;
  }
  const bool spec_only = node.payload.get<ast::ExprMethodCall>().spec_only;
  // A float range has no sequence to iterate: `Range<T>::into_iter`
  // resolves for any T, but the cursor arithmetic is integer-only, so
  // the `for` desugar is rejected here rather than inside `core`.
  if (name == "into_iter") {
    ir::TypeIdx element = error_type();
    if (range_element(nominal, element) && is_float_tag(tag_of(element))) {
      const u32 index = bag.emit<i18n::Key::AnalyzerFloatRangeDoesNotIterate>(
          DiagCode::InvalidOperation, span);
      (void)index;
      return error_type();
    }
  }
  const std::span<const ast::TypeIdx> method_type_args =
      node.payload.get<ast::ExprMethodCall>().type_args;
  // A variadic slot has no static type at the definition-site check.
  // Its Display capability is the spec's: record a dispatch row keyed on
  // the marker, which lowering resolves against the slot's actual type.
  CheckedModule::MethodInfo* slot_method = nullptr;
  const bool slot_receiver = receiver.idx == variadic_slot_type().idx;
  const usize slot_args = node.payload.get<ast::ExprMethodCall>().args.size();
  const bool slot_display =
      slot_receiver && (name == "display" || name == "display_precision");
  if (slot_display) {
    const std::string_view spec_name =
        name == "display" ? "Display" : "DisplayPrecision";
    if (SpecEntry* entry = find_spec_in_scope(module, spec_name)) {
      const u32 spec = static_cast<u32>(entry - specs.data());
      std::vector<ir::TypeIdx> params;
      ir::TypeIdx ret = ir::TypeIdx::invalid();
      CheckedModule::ReceiverKind receiver_kind =
          CheckedModule::ReceiverKind::None;
      // The declared params include the receiver; the call spells the
      // rest. Deriving the arity here keeps the checker from knowing
      // either display spec's signature shape.
      if (spec_method_sig(spec, name, {}, receiver, module, {}, params, ret,
                          receiver_kind) &&
          slot_args + 1 == params.size()) {
        slot_method = &add_method(module, {.self_type = receiver,
                                           .name = name,
                                           .params = std::move(params),
                                           .ret = ret,
                                           .receiver = receiver_kind,
                                           .item = ast::ItemIdx::invalid(),
                                           .spec = spec,
                                           .method_args = {}});
      }
    }
  }
  const CheckedModule::MethodInfo* method = slot_method;
  if (method == nullptr) {
    // A call that spells type arguments can only resolve a method that
    // declares them; one without reaches the eager methods and the spec
    // implementations first.
    // A call that spells type arguments reaches the spec path too:
    // a spec impl's generic method instantiates against its declaration.
    method = lookup_method(nominal, name, module, node.span, spec_only, U32_MAX,
                           method_type_args);
    // The fallback does not rescue a refusal a bound already reported
    // : the definition-site dispatch named the parameter, and
    // the generic message would only repeat it.
    if (method == nullptr && !spec_only && !bound_failure_) {
      bound_failure_ = false;
      method = instantiate_generic_method(
          module, nominal, name, method_type_args,
          node.payload.get<ast::ExprMethodCall>().args, span);
    }
  }
  // A method whose declaration is `unsafe` needs the opt-in at its call
  // site, the way a free function does - through an impl's item or,
  // for a bound dispatch, through the spec method the row names.
  if (method != nullptr && method_is_unsafe(*method) && unsafe_depth == 0) {
    const u32 index = bag.emit<i18n::Key::AnalyzerUnsafeCall>(
        DiagCode::UnsafeOperation, node.span, name);
    (void)index;
  }
  if (method == nullptr) {
    if (spec_only) {
      // The `for` desugar's generated `next` reaches the cursor
      // through a spec or not at all, so an inherent method of the
      // same name cannot stand in for `Iterator`.
      const u32 index = bag.emit<i18n::Key::AnalyzerForRequiresIterator>(
          DiagCode::UnknownValue, span);
      (void)index;
    } else if (!bound_failure_) {
      // A bound that refused the instantiation already named the type;
      // a second "no method" would only repeat it.
      const u32 index =
          diag::emit_did_you_mean<i18n::Key::AnalyzerUnknownMethod,
                                  i18n::Key::AnalyzerDidYouMean>(
              bag, DiagCode::UnknownValue,
              node.payload.get<ast::ExprMethodCall>().name.span,
              spelling_method_on(nominal, name),
              node.payload.get<ast::ExprMethodCall>().name.span, name);
      (void)index;
    }
    for (ast::ExprIdx arg : node.payload.get<ast::ExprMethodCall>().args) {
      check_expr(module, arg, nullptr);
    }
    return error_type();
  }
  if (method->item.is_valid()) {
    const ast::ItemNode& method_item = ast.items[method->item];
    if (method_item.kind == ast::ItemKind::Fn) {
      modules[module].references.push_back(
          {node.payload.get<ast::ExprMethodCall>().name.span,
           method_item.payload.get<ast::ItemFn>().name.span});
    }
  }
  if (method->receiver == CheckedModule::ReceiverKind::None) {
    const u32 index = bag.emit<i18n::Key::AnalyzerAssociatedFunctionAsMethod>(
        DiagCode::InvalidOperation,
        node.payload.get<ast::ExprMethodCall>().name.span, name);
    (void)index;
    return error_type();
  }
  record_call(module, expr, method);
  // A const initializer's method call is interpreted by the comp
  // evaluator, which reads the callee's typed expressions; type the
  // body now, where the bodies sweep would otherwise come too late.
  if (comp_eval_depth > 0 || prechecking_fn_ > 0) {
    precheck_called_method(*method);
  }
  // The receiver coerces to a declared borrow; coercion itself is
  // erased at this level and materialized by lowering.
  const ir::TypeIdx declared = method->params[0];
  // A method that takes `&mut self` needs a `mut` binding when the
  // receiver owns the value: a `&mut T` the binding already holds
  // reborrows without one.
  if (tag_of(declared) == ir::TypeTag::MutRef) {
    const ast::ExprIdx recv_expr =
        node.payload.get<ast::ExprMethodCall>().receiver;
    if (ast.exprs[recv_expr].kind == ast::ExprKind::Path) {
      const ast::PathIdx recv_path =
          ast.exprs[recv_expr].payload.get<ast::ExprPath>().idx;
      const std::span<const ast::Ident> recv_segments =
          ast.paths[recv_path].segments;
      if (recv_segments.size() == 1) {
        const Local* recv_local = lookup_local(recv_segments[0].name);
        if (recv_local != nullptr && !recv_local->is_mut &&
            tag_of(recv_local->type) != ir::TypeTag::Ref &&
            tag_of(recv_local->type) != ir::TypeTag::MutRef) {
          const u32 index = bag.emit<i18n::Key::AnalyzerMutMethodNeedsMut>(
              DiagCode::BadAssignment, recv_segments[0].span, name);
          (void)index;
        }
      }
    }
  }
  if (receiver.idx != declared.idx) {
    bool coerced = false;
    if (tag != ir::TypeTag::Ref && tag != ir::TypeTag::MutRef) {
      const ir::TypeTag declared_tag = tag_of(declared);
      if ((declared_tag == ir::TypeTag::Ref ||
           declared_tag == ir::TypeTag::MutRef) &&
          builder.ref_types()[builder.types()[declared].as_ref()].pointee.idx ==
              receiver.idx) {
        coerced = true;
      }
    } else if (coerces_to_shared(declared, receiver)) {
      // `&mut T` reaching a `&Self` receiver is a shared reborrow, the
      // same coercion an argument position gets.
      coerced = true;
    }
    if (!coerced) {
      const u32 index = bag.emit<i18n::Key::AnalyzerReceiverTypeMismatch>(
          DiagCode::TypeMismatch,
          ast.exprs[node.payload.get<ast::ExprMethodCall>().receiver].span);
      (void)index;
      return error_type();
    }
  }
  std::vector<ir::TypeIdx> rest(method->params.begin() + 1,
                                method->params.end());
  std::vector<bool> comp_flags = comp_param_flags(method->item);
  // The receiver has no call-site argument; drop its flag with it.
  std::vector<bool> rest_flags;
  if (comp_flags.size() == method->params.size() && !comp_flags.empty()) {
    rest_flags.assign(comp_flags.begin() + 1, comp_flags.end());
  }
  std::vector<diag::Span> rest_spans;
  {
    const std::vector<diag::Span> all_spans = param_spans_of(method->item);
    if (all_spans.size() == method->params.size() && !all_spans.empty()) {
      rest_spans.assign(all_spans.begin() + 1, all_spans.end());
    }
  }
  check_call_args(module, node.payload.get<ast::ExprMethodCall>().args, rest,
                  rest_flags, span, name, false, false,
                  ir::TypeIdx(base::INVALID_IDX), rest_spans);
  if (expected != nullptr) {
    return unify(*expected, method->ret, span, "method call");
  }
  return method->ret;
}

ir::TypeIdx Checker::check_field(u32 module,
                                 ast::ExprIdx expr,
                                 const ir::TypeIdx* expected,
                                 analyzer::ReferenceAccess access) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::Ident field_name = node.payload.get<ast::ExprField>().name;
  ir::TypeIdx receiver =
      check_expr(module, node.payload.get<ast::ExprField>().receiver, nullptr);
  if (is_error(receiver)) {
    return error_type();
  }
  // Field access sees through references (method receivers are
  // commonly `&Self`); borrow checking is a later stage.
  while (tag_of(receiver) == ir::TypeTag::Ref ||
         tag_of(receiver) == ir::TypeTag::MutRef) {
    receiver = builder.ref_types()[builder.types()[receiver].as_ref()].pointee;
  }
  const ir::TypeTag tag = tag_of(receiver);
  if (tag == ir::TypeTag::Struct) {
    const ir::StructType struct_type =
        builder.struct_types()[builder.types()[receiver].as_struct()];
    NominalEntry* owner = nullptr;
    u32 field_index = 0;
    bool named = false;
    bool is_pub = false;
    diag::Span declaration{};
    // A field's type is a storage copy of the declared type, so owner
    // lookup follows the copy back to its origin.
    const ir::TypeIdx origin = type_origin(receiver);
    const auto declaring = nominal_by_type_.find(origin.idx);
    if (declaring != nominal_by_type_.end()) {
      NominalEntry& entry = nominals[declaring->second];
      named =
          find_field(entry, field_name.name, field_index, is_pub, declaration);
      if (named) {
        owner = &entry;
      }
    }
    if (owner == nullptr) {
      // A generic struct instance carries no NominalEntry; its
      // declaration lives on the owning nominal, which the instance the
      // type names holds. This asked every instance in the package which
      // one it was, per field read.
      if (const GenericInstance* instance = generic_find(origin)) {
        owner = &nominals[instance->nominal];
        named = find_field(*owner, field_name.name, field_index, is_pub,
                           declaration);
      }
    }
    if (owner == nullptr) {
      const u32 index = bag.emit<i18n::Key::AnalyzerUnknownField>(
          DiagCode::UnknownValue, field_name.span, field_name.name);
      (void)index;
      return error_type();
    }
    // A missing name on a resolved owner must not index past the end.
    if (!named) {
      const u32 index = diag::emit_did_you_mean<i18n::Key::AnalyzerUnknownField,
                                                i18n::Key::AnalyzerDidYouMean>(
          bag, DiagCode::UnknownValue, field_name.span,
          spelling_field_in_struct(*owner, field_name.name), field_name.span,
          field_name.name);
      (void)index;
      return error_type();
    }
    modules[module].references.push_back(
        {field_name.span, declaration, access});
    if (!check_field_access(module, owner->module, is_pub, field_name.span,
                            field_name.name, owner->name)) {
      return error_type();
    }
    // A field type is stored as a copy of the declared type; the
    // reader wants the type itself, or an enum instance loses its
    // variants.
    const ir::TypeIdx result = type_origin(struct_type.fields[field_index]);
    if (expected != nullptr) {
      return unify(*expected, result, node.span, "field");
    }
    return result;
  }
  if (tag == ir::TypeTag::Tuple) {
    const ir::TupleType tuple_type =
        builder.tuple_types()[builder.types()[receiver].as_tuple()];
    u32 index = 0;
    bool digits = !field_name.name.empty();
    for (char c : field_name.name) {
      if (c < '0' || c > '9') {
        digits = false;
        break;
      }
      index = index * 10 + static_cast<u32>(c - '0');
    }
    if (!digits || index >= tuple_type.elements.size()) {
      const u32 diag = bag.emit<i18n::Key::AnalyzerUnknownTupleField>(
          DiagCode::UnknownValue, field_name.span, field_name.name);
      (void)diag;
      return error_type();
    }
    const ir::TypeIdx result = tuple_type.elements[index];
    if (expected != nullptr) {
      return unify(*expected, result, node.span, "field");
    }
    return result;
  }
  const u32 index = bag.emit<i18n::Key::AnalyzerNoFields>(
      DiagCode::InvalidOperation, node.span, pretty_tag(tag));
  (void)index;
  return error_type();
}

ir::TypeIdx Checker::check_struct_expr(u32 module,
                                       ast::ExprIdx expr,
                                       const ir::TypeIdx* expected) {
  const ast::ExprNode& node = ast.exprs[expr];
  NominalEntry* nominal =
      resolve_struct_path(module, node.payload.get<ast::ExprStruct>().path);
  if (nominal == nullptr) {
    for (const ast::ExprFieldInit& field :
         node.payload.get<ast::ExprStruct>().init) {
      check_expr(module, field.value, nullptr);
    }
    if (node.payload.get<ast::ExprStruct>().base_expr.is_valid()) {
      check_expr(module, node.payload.get<ast::ExprStruct>().base_expr,
                 nullptr);
    }
    return error_type();
  }
  ir::TypeIdx struct_type = error_type();
  const GenericInstance* instance = nullptr;
  if (nominal_params(*nominal).empty()) {
    struct_type = intern_nominal(*nominal);
  } else {
    // A generic struct takes its instantiation from the path's type
    // arguments when it has them, otherwise from the expectation. The
    // expectation may be a field storage copy, so it is followed to
    // its origin.
    std::vector<ir::TypeIdx> explicit_args;
    const std::span<const ast::GenericParam> params = nominal_params(*nominal);
    const std::span<const ast::TypeIdx> written =
        node.payload.get<ast::ExprStruct>().type_args;
    explicit_args.reserve(written.size());
    for (usize i = 0; i < written.size(); ++i) {
      // A value parameter takes its argument as a value, exactly as the
      // type path's turbofish does.
      if (i < params.size() && is_value_param(ast, params[i])) {
        u64 value = 0;
        if (!resolve_value_argument(module, written[i], params[i].name.name,
                                    node.span, value)) {
          return error_type();
        }
        explicit_args.push_back(builder.const_type(value));
        continue;
      }
      const ir::TypeIdx resolved = resolve_type(module, written[i], nullptr);
      if (is_error(resolved)) {
        return error_type();
      }
      explicit_args.push_back(resolved);
    }
    instance = !explicit_args.empty()
                   ? generic_find(instantiate_generic(nominal_index(nominal),
                                                      explicit_args, node.span))
               : expected != nullptr ? generic_find(type_origin(*expected))
                                     : nullptr;
    if (instance == nullptr || instance->nominal != nominal_index(nominal)) {
      const u32 index = bag.emit<i18n::Key::AnalyzerCannotInferType>(
          DiagCode::InvalidOperation, node.span);
      (void)index;
      for (const ast::ExprFieldInit& field :
           node.payload.get<ast::ExprStruct>().init) {
        check_expr(module, field.value, nullptr);
      }
      return error_type();
    }
    struct_type = instance->type;
  }
  GenericScope kept{type_params.size(), value_params.size()};
  if (instance != nullptr) {
    kept = push_generic_scope(*instance);
  }
  const ast::ItemNode& decl = ast.items[nominal->item];
  // A copy, not a reference: checking a field's value can intern a type
  // and move the table this names.
  const ir::StructType fields =
      builder.struct_types()[builder.types()[struct_type].as_struct()];
  std::vector<bool> seen(decl.payload.get<ast::ItemStruct>().fields.size(),
                         false);
  for (const ast::ExprFieldInit& field :
       node.payload.get<ast::ExprStruct>().init) {
    u32 index = 0;
    bool is_pub = false;
    diag::Span declaration{};
    if (!find_field(*nominal, field.name.name, index, is_pub, declaration)) {
      // A field this literal already initialized is not a useful
      // suggestion: applying it would turn the typo into a duplicate.
      std::vector<std::string_view> candidates;
      const auto& decl_fields = decl.payload.get<ast::ItemStruct>().fields;
      for (usize i = 0; i < seen.size(); ++i) {
        if (!seen[i] && !decl_fields[i].name.name.empty()) {
          candidates.push_back(decl_fields[i].name.name);
        }
      }
      const u32 diag = diag::emit_did_you_mean<i18n::Key::AnalyzerUnknownField,
                                               i18n::Key::AnalyzerDidYouMean>(
          bag, DiagCode::UnknownValue, field.name.span,
          text::best_match(field.name.name, candidates), field.name.span,
          field.name.name);
      (void)diag;
      check_expr(module, field.value, nullptr);
      continue;
    }
    modules[module].references.push_back({field.name.span, declaration});
    (void)check_field_access(module, nominal->module, is_pub, field.name.span,
                             field.name.name, nominal->name);
    if (seen[index]) {
      const u32 diag = bag.emit<i18n::Key::AnalyzerDuplicateField>(
          DiagCode::DuplicateDefinition, field.name.span, field.name.name);
      (void)diag;
      check_expr(module, field.value, nullptr);
      continue;
    }
    seen[index] = true;
    const ir::TypeIdx field_type = fields.fields[index];
    const ir::TypeIdx actual = check_expr(module, field.value, &field_type);
    unify(field_type, actual, ast.exprs[field.value].span, "field");
  }
  if (node.payload.get<ast::ExprStruct>().base_expr.is_valid()) {
    const ir::TypeIdx base = check_expr(
        module, node.payload.get<ast::ExprStruct>().base_expr, nullptr);
    unify(struct_type, base,
          ast.exprs[node.payload.get<ast::ExprStruct>().base_expr].span,
          "struct update base");
  } else {
    for (usize i = 0; i < seen.size(); ++i) {
      if (!seen[i]) {
        const u32 diag = bag.emit<i18n::Key::AnalyzerMissingField>(
            DiagCode::ArityError, node.span,
            decl.payload.get<ast::ItemStruct>().fields[i].name.name);
        (void)diag;
      }
    }
  }
  if (expected != nullptr) {
    const ir::TypeIdx result =
        unify(*expected, struct_type, node.span, "struct");
    pop_generic_scope(kept);
    return result;
  }
  pop_generic_scope(kept);
  return struct_type;
}

// `?` propagates within one enum type: the scrutinee and the enclosing
// return type must be the same type. The first variant yields its
// first payload; any other variant returns the scrutinee unchanged.
ir::TypeIdx Checker::check_question(u32 module,
                                    ast::ExprIdx expr,
                                    const ir::TypeIdx* expected) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ir::TypeIdx inner =
      check_expr(module, node.payload.get<ast::ExprQuestion>().inner, nullptr);
  if (is_error(inner)) {
    return error_type();
  }
  if (tag_of(inner) != ir::TypeTag::Enum) {
    const u32 index = bag.emit<i18n::Key::AnalyzerTryNeedsEnumOperand>(
        DiagCode::BadQuestion, node.span);
    (void)index;
    return error_type();
  }
  if (tag_of(fn_ret) != ir::TypeTag::Enum) {
    const u32 index = bag.emit<i18n::Key::AnalyzerTryNeedsEnclosingFunction>(
        DiagCode::BadQuestion, node.span);
    (void)index;
    return error_type();
  }
  if (inner.idx != fn_ret.idx) {
    const u32 index = bag.emit<i18n::Key::AnalyzerTryTypeMismatch>(
        DiagCode::BadQuestion, node.span);
    (void)index;
    return error_type();
  }
  const ir::EnumType& shape =
      builder.enum_types()[builder.types()[inner].as_enum()];
  if (shape.variants.size() < 2) {
    const u32 index = bag.emit<i18n::Key::AnalyzerTryNeedsSuccessFailure>(
        DiagCode::BadQuestion, node.span);
    (void)index;
    return error_type();
  }
  const ir::EnumVariantType first =
      builder.enum_variant_types()[shape.variants.head()];
  if (first.fields.empty()) {
    const u32 index = bag.emit<i18n::Key::AnalyzerTryNeedsValueVariant>(
        DiagCode::BadQuestion, node.span);
    (void)index;
    return error_type();
  }
  const ir::TypeIdx ok = first.fields.head();
  if (expected != nullptr) {
    return unify(*expected, ok, node.span, "'?'");
  }
  return ok;
}

ir::TypeIdx Checker::check_cast(u32 module,
                                ast::ExprIdx expr,
                                const ir::TypeIdx* expected) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprIdx operand = node.payload.get<ast::ExprCast>().inner;
  const ir::TypeIdx target =
      resolve_type(module, node.payload.get<ast::ExprCast>().type, nullptr);
  // An unsuffixed integer literal whose magnitude only the target
  // holds takes the target's type, so a value past `i32` can still be
  // spelled. One that fits its default `i32` keeps it, and the cast
  // then converts it: `300 as u8` truncates rather than tripping the
  // literal's range check. A suffixed literal keeps its own type, which
  // the cast converts. The target reaches the digits through the `-` or
  // `~` the literal wears, so `-9223372036854775808 as i64` casts the
  // signed minimum instead of subtracting it from an out-of-range
  // `i32`.
  ast::ExprIdx lit = operand;
  bool negated = false;
  while (ast.exprs[lit].kind == ast::ExprKind::Unary) {
    const ast::ExprUnary& unary = ast.exprs[lit].payload.get<ast::ExprUnary>();
    if (unary.op != ast::UnaryOp::Neg && unary.op != ast::UnaryOp::BitNot) {
      break;
    }
    negated = unary.op == ast::UnaryOp::Neg;
    lit = unary.inner;
  }
  bool retypes = false;
  if (is_unsuffixed_int_literal(lit) && is_integer_tag(tag_of(target))) {
    const ast::Literal& value =
        ast.literals[ast.exprs[lit].payload.get<ast::ExprLiteral>().value];
    retypes = int_literal_fits(value.spelling, tag_of(target),
                               value.is_negative != negated);
  }
  const ir::TypeIdx inner =
      check_expr(module, operand, retypes ? &target : nullptr);
  if (is_error(inner) || is_error(target)) {
    return error_type();
  }
  const ir::TypeTag from = tag_of(inner);
  const ir::TypeTag to = tag_of(target);
  const bool numeric_from =
      is_integer_tag(from) || is_float_tag(from) || from == ir::TypeTag::I1;
  const bool numeric_to =
      is_integer_tag(to) || is_float_tag(to) || to == ir::TypeTag::I1;
  const bool text_cast = (from == ir::TypeTag::Char &&
                          (to == ir::TypeTag::U8 || to == ir::TypeTag::Rune)) ||
                         (from == ir::TypeTag::Rune && to == ir::TypeTag::U32);
  if (from == ir::TypeTag::Never || (numeric_from && numeric_to) || text_cast) {
    if (expected != nullptr) {
      return unify(*expected, target, node.span, "cast");
    }
    return target;
  }
  // Pointer casts are safe: they move the address around, they do not
  // read through it. A raw pointer crosses to and from every raw
  // pointer and every integer; a reference crosses to a raw pointer of
  // no more exclusive a kind and to an integer. A reference to a slice
  // is the fat view itself, so it has no thin address to hand out.
  const bool raw_from = ir::is_raw_ptr_type(from);
  const bool raw_to = ir::is_raw_ptr_type(to);
  const bool ref_from = from == ir::TypeTag::Ref || from == ir::TypeTag::MutRef;
  const bool integer_from = is_integer_tag(from) && from != ir::TypeTag::I1;
  const bool integer_to = is_integer_tag(to) && to != ir::TypeTag::I1;
  bool thin_reference = false;
  if (ref_from) {
    const ir::TypeIdx pointee =
        builder.ref_types()[builder.types()[inner.idx].as_ref()].pointee;
    thin_reference = builder.types()[pointee.idx].tag != ir::TypeTag::Slice;
  }
  const bool through_raw =
      (raw_from && (raw_to || integer_to)) || (integer_from && raw_to) ||
      (ref_from && thin_reference &&
       ((to == ir::TypeTag::RawPtr || integer_to) ||
        (to == ir::TypeTag::RawMutPtr && from == ir::TypeTag::MutRef)));
  if (through_raw) {
    if (expected != nullptr) {
      return unify(*expected, target, node.span, "cast");
    }
    return target;
  }
  const u32 index = bag.emit<i18n::Key::AnalyzerInvalidCast>(
      DiagCode::InvalidOperation, node.span, pretty_tag(from), pretty_tag(to));
  (void)index;
  return error_type();
}

ir::TypeIdx Checker::check_index(u32 module,
                                 ast::ExprIdx expr,
                                 const ir::TypeIdx* expected) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprIndex& index = node.payload.get<ast::ExprIndex>();
  const ir::TypeIdx receiver = check_expr(module, index.receiver, nullptr);
  const ir::TypeIdx position = check_expr(module, index.index, nullptr);
  if (is_error(receiver) || is_error(position)) {
    return error_type();
  }
  // Selecting a variadic slot is shape access: the index must be an
  // integer, and the element type is resolved at the call site where
  // the collected arguments are known.
  if (receiver.idx == variadic_shape_type().idx) {
    if (!is_integer_tag(tag_of(position))) {
      const u32 diag = bag.emit<i18n::Key::AnalyzerArrayIndexNotInteger>(
          DiagCode::TypeMismatch, ast.exprs[index.index].span);
      (void)diag;
      return error_type();
    }
    if (fn_variadic_element.is_valid()) {
      return fn_variadic_element;
    }
    return variadic_slot_type();
  }
  ir::TypeIdx element = error_type();
  if (range_element(position, element)) {
    bool unsized = false;
    const ir::TypeIdx run =
        check_run_index(receiver, element, expected, node.span, unsized);
    if (is_error(run)) {
      return error_type();
    }
    if (unsized) {
      // `[E]` is unsized, so a bare run of a fixed array cannot be a
      // value: the borrow is the spelling that names it.
      const u32 diag = bag.emit<i18n::Key::AnalyzerArrayRunNeedsBorrow>(
          DiagCode::InvalidOperation, node.span);
      (void)diag;
      return error_type();
    }
    return run;
  }
  if (!is_error(index_nominal(receiver)) || is_param_value(receiver)) {
    return check_spec_index(module, expr, receiver, position, index.index,
                            expected, false);
  }
  return check_element_index(receiver, position, index.index, expected,
                             node.span);
}

ir::TypeIdx Checker::check_element_index(ir::TypeIdx receiver,
                                         ir::TypeIdx position,
                                         ast::ExprIdx index_expr,
                                         const ir::TypeIdx* expected,
                                         diag::Span span) {
  if (!is_integer_tag(tag_of(position))) {
    const u32 diag = bag.emit<i18n::Key::AnalyzerArrayIndexNotInteger>(
        DiagCode::TypeMismatch, ast.exprs[index_expr].span);
    (void)diag;
    return error_type();
  }
  if (tag_of(receiver) == ir::TypeTag::Array) {
    const ir::ArrayType array =
        builder.array_types()[builder.types()[receiver].as_array()];
    if (expected != nullptr) {
      return unify(*expected, array.element, span, "index");
    }
    return array.element;
  }
  if (tag_of(receiver) == ir::TypeTag::Ref ||
      tag_of(receiver) == ir::TypeTag::MutRef) {
    const ir::TypeIdx pointee =
        builder.ref_types()[builder.types()[receiver].as_ref()].pointee;
    if (tag_of(pointee) == ir::TypeTag::Slice) {
      const ir::SliceType slice =
          builder.slice_types()[builder.types()[pointee].as_slice()];
      if (expected != nullptr) {
        return unify(*expected, slice.element, span, "index");
      }
      return slice.element;
    }
  }
  const u32 diag = bag.emit<i18n::Key::AnalyzerCannotIndex>(
      DiagCode::InvalidOperation, span, pretty_tag(tag_of(receiver)));
  (void)diag;
  return error_type();
}

ir::TypeIdx Checker::check_spec_index(u32 module,
                                      ast::ExprIdx expr,
                                      ir::TypeIdx receiver,
                                      ir::TypeIdx position,
                                      ast::ExprIdx index_expr,
                                      const ir::TypeIdx* expected,
                                      bool mutating) {
  const ir::TypeIdx nominal = index_nominal(receiver);
  if (is_error(nominal)) {
    return error_type();
  }
  // The operator reaches the compiler's spec by identity, so it does
  // not need `Index` in scope; the spec only exists when the standard
  // library is staged.
  const std::string_view spec_name = mutating ? "IndexMut" : "Index";
  const std::string_view method_name = mutating ? "index_mut" : "index";
  const u32 spec = operator_spec(spec_name);
  const CheckedModule::MethodInfo* method =
      spec == U32_MAX ? nullptr
                      : lookup_method(nominal, method_name, module,
                                      ast.exprs[expr].span, true, spec);
  if (method == nullptr ||
      method->receiver == CheckedModule::ReceiverKind::None ||
      method->params.size() != 2) {
    if (!bound_failure_) {
      const u32 diag = bag.emit<i18n::Key::AnalyzerMissingOperatorSpec>(
          DiagCode::InvalidOperation, ast.exprs[index_expr].span, spec_name);
      (void)diag;
    }
    return error_type();
  }
  // The spec fixes the index type, so a bare literal adopts it rather
  // than keeping the default it was checked with.
  if (!types_equal(method->params[1], position) &&
      is_integer_tag(tag_of(method->params[1])) &&
      is_bare_int_literal(index_expr)) {
    position = check_expr(module, index_expr, &method->params[1]);
    if (is_error(position)) {
      return error_type();
    }
  }
  if (is_error(unify(method->params[1], position, ast.exprs[index_expr].span,
                     "index"))) {
    return error_type();
  }
  const ir::TypeTag ret_tag = tag_of(method->ret);
  if (ret_tag != ir::TypeTag::Ref && ret_tag != ir::TypeTag::MutRef) {
    return error_type();
  }
  // The operator names the element, the way `a[i]` over an array does;
  // the implementation's reference is the place behind it.
  const ir::TypeIdx element =
      builder.ref_types()[builder.types()[method->ret.idx].as_ref()].pointee;
  record_call(module, expr, method);
  if (expected != nullptr) {
    return unify(*expected, element, ast.exprs[expr].span, "index");
  }
  return element;
}

ir::TypeIdx Checker::check_spec_equality(u32 module,
                                         ast::ExprIdx expr,
                                         ir::TypeIdx type,
                                         const ir::TypeIdx* expected) {
  // `==` and `!=` both reach `eq`; `!=` is the negation, which
  // lowering applies to the call's result.
  const u32 spec = operator_spec("PartialEq");
  const CheckedModule::MethodInfo* method =
      spec == U32_MAX
          ? nullptr
          : lookup_method(type, "eq", module, ast.exprs[expr].span, true, spec);
  if (method == nullptr ||
      method->receiver != CheckedModule::ReceiverKind::Shared ||
      method->params.size() != 2) {
    if (!bound_failure_) {
      const u32 diag = bag.emit<i18n::Key::AnalyzerMissingOperatorSpec>(
          DiagCode::InvalidOperation, ast.exprs[expr].span, "PartialEq");
      (void)diag;
    }
    return error_type();
  }
  record_call(module, expr, method);
  const ir::TypeIdx boolean = builder.primitive(ir::TypeTag::I1);
  if (expected != nullptr) {
    return unify(*expected, boolean, ast.exprs[expr].span, "comparison");
  }
  return boolean;
}

// The spec an arithmetic operator names, its method, and how many
// parameters the method takes with its receiver; empty for an
// operator that has no spec (bitwise, shifts).
struct ArithmeticNames {
  std::string_view spec;
  std::string_view method;
  u32 params = 0;
};

static ArithmeticNames arithmetic_names(ast::BinaryOp op) {
  switch (op) {
    case ast::BinaryOp::Add: return {"Add", "add", 2};
    case ast::BinaryOp::Sub: return {"Sub", "sub", 2};
    case ast::BinaryOp::Mul: return {"Mul", "mul", 2};
    case ast::BinaryOp::Div: return {"Div", "div", 2};
    case ast::BinaryOp::Mod: return {"Rem", "rem", 2};
    case ast::BinaryOp::Pow: return {"Pow", "pow", 2};
    default: return {};
  }
}

ir::TypeIdx Checker::check_spec_arithmetic(u32 module,
                                           ast::ExprIdx expr,
                                           ir::TypeIdx type,
                                           std::string_view spec_name,
                                           std::string_view method_name,
                                           u32 params,
                                           const ir::TypeIdx* expected) {
  const u32 spec = operator_spec(spec_name);
  const CheckedModule::MethodInfo* method =
      spec == U32_MAX ? nullptr
                      : lookup_method(type, method_name, module,
                                      ast.exprs[expr].span, true, spec);
  if (method == nullptr ||
      method->receiver != CheckedModule::ReceiverKind::ByValue ||
      method->params.size() != params) {
    if (!bound_failure_) {
      const u32 diag = bag.emit<i18n::Key::AnalyzerMissingOperatorSpec>(
          DiagCode::InvalidOperation, ast.exprs[expr].span, spec_name);
      (void)diag;
    }
    return error_type();
  }
  record_call(module, expr, method);
  if (is_error(unify(type, method->ret, ast.exprs[expr].span, "arithmetic"))) {
    return error_type();
  }
  if (expected != nullptr) {
    return unify(*expected, method->ret, ast.exprs[expr].span, "arithmetic");
  }
  return method->ret;
}

ir::TypeIdx Checker::check_spec_ordering(u32 module,
                                         ast::ExprIdx expr,
                                         ir::TypeIdx type,
                                         const ir::TypeIdx* expected) {
  // Every ordered comparison reaches `partial_cmp`; a `None` makes all
  // four false, which lowering folds in. `Ord`'s `cmp` answers the
  // same question for a type that never returns `None`.
  const u32 spec = operator_spec("PartialOrd");
  const CheckedModule::MethodInfo* method =
      spec == U32_MAX ? nullptr
                      : lookup_method(type, "partial_cmp", module,
                                      ast.exprs[expr].span, true, spec);
  if (method == nullptr ||
      method->receiver != CheckedModule::ReceiverKind::Shared ||
      method->params.size() != 2) {
    if (!bound_failure_) {
      const u32 diag = bag.emit<i18n::Key::AnalyzerMissingOperatorSpec>(
          DiagCode::InvalidOperation, ast.exprs[expr].span, "PartialOrd");
      (void)diag;
    }
    return error_type();
  }
  record_call(module, expr, method);
  const ir::TypeIdx boolean = builder.primitive(ir::TypeTag::I1);
  if (expected != nullptr) {
    return unify(*expected, boolean, ast.exprs[expr].span, "comparison");
  }
  return boolean;
}

ir::TypeIdx Checker::check_run_index(ir::TypeIdx receiver,
                                     ir::TypeIdx element,
                                     const ir::TypeIdx* expected,
                                     diag::Span span,
                                     bool& unsized) {
  unsized = false;
  if (!is_integer_tag(tag_of(element))) {
    const u32 diag = bag.emit<i18n::Key::AnalyzerRangeEndpointNotInteger>(
        DiagCode::TypeMismatch, span);
    (void)diag;
    return error_type();
  }
  const ir::TypeTag tag = tag_of(receiver);
  if (tag == ir::TypeTag::Array) {
    const ir::ArrayType array =
        builder.array_types()[builder.types()[receiver].as_array()];
    unsized = true;
    const ir::TypeIdx run = builder.slice_type(array.element);
    if (expected != nullptr) {
      return unify(*expected, run, span, "index");
    }
    return run;
  }
  if (tag == ir::TypeTag::Ref || tag == ir::TypeTag::MutRef) {
    const ir::TypeIdx pointee =
        builder.ref_types()[builder.types()[receiver].as_ref()].pointee;
    if (tag_of(pointee) == ir::TypeTag::Slice) {
      // Re-slicing keeps the view's kind: `sl[1..]` on `&mut [T]`
      // still writes.
      if (expected != nullptr) {
        return unify(*expected, receiver, span, "index");
      }
      return receiver;
    }
  }
  if (tag == ir::TypeTag::Str) {
    const ir::TypeIdx str = builder.primitive(ir::TypeTag::Str);
    if (expected != nullptr) {
      return unify(*expected, str, span, "index");
    }
    return str;
  }
  const u32 diag = bag.emit<i18n::Key::AnalyzerCannotIndexWithRange>(
      DiagCode::InvalidOperation, span, pretty_tag(tag));
  (void)diag;
  return error_type();
}

// A range expression is `Range<T>` data. The element type comes from
// the endpoints: an expected `Range<E>` pins it, otherwise the present
// endpoints agree, with a bare integer literal adapting to the other
// side exactly as it does in a binary operation. With neither endpoint
// present (`..`) the language's unsuffixed default applies.

namespace {

// Unwrap `-x` and `~x` chains to the literal underneath, so an
// unsuffixed `-1` typed against a register width is literal-checked
// rather than defaulted to i32. Returns the root expression.
const ast::ExprIdx asm_literal_root(const ast::AstArena& ast,
                                    ast::ExprIdx expr) {
  for (;;) {
    const ast::ExprNode& node = ast.exprs[expr];
    if (node.kind != ast::ExprKind::Unary) {
      return expr;
    }
    const ast::ExprUnary& unary = node.payload.get<ast::ExprUnary>();
    if (unary.op != ast::UnaryOp::Neg && unary.op != ast::UnaryOp::BitNot) {
      return expr;
    }
    expr = unary.inner;
  }
}

}  // namespace

// The `asm(...)` expression. The opt-in check is the same one a raw
// pointer dereference gets: the block's own rules apply to its value,
// what the template does is the writer's to keep.
ir::TypeIdx Checker::check_asm(u32 module,
                               ast::ExprIdx expr,
                               const ir::TypeIdx* expected) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprAsm& asm_expr = node.payload.get<ast::ExprAsm>();
  require_unsafe(node.span, "an inline `asm` block");

  // A register may be bound once across the whole operand list, and
  // clobbers may not name one an operand uses.
  std::vector<std::string_view> used;
  used.reserve(asm_expr.operands.size() + asm_expr.clobbers.size());
  const auto note_used = [&used](std::string_view reg) -> bool {
    for (std::string_view seen : used) {
      if (seen == reg) {
        return false;
      }
    }
    used.push_back(reg);
    return true;
  };
  const auto duplicate = [this](std::string_view reg, diag::Span span) {
    const u32 index = bag.emit<i18n::Key::AnalyzerAsmDuplicateRegister>(
        DiagCode::BadAsm, span, reg);
    (void)index;
  };

  const ir::PointerWidth width = this->width;
  usize outputs = 0;
  ir::TypeIdx output_type = ir::TypeIdx::invalid();

  for (const ast::AsmOperand& operand : asm_expr.operands) {
    const ir::AsmRegister* known = ir::find_asm_register(operand.reg);
    if (known == nullptr) {
      const u32 index = bag.emit<i18n::Key::AnalyzerAsmUnknownRegister>(
          DiagCode::BadAsm, operand.span, operand.reg);
      (void)index;
    }
    const u32 bits = known != nullptr ? known->bits : 64;
    if (!note_used(operand.reg)) {
      duplicate(operand.reg, operand.span);
    }
    const bool is_out = operand.kind == ast::AsmOperandKind::Out;
    if (is_out) {
      ++outputs;
      output_type = builder.primitive(bits == 32   ? ir::TypeTag::I32
                                      : bits == 16 ? ir::TypeTag::I16
                                      : bits == 8  ? ir::TypeTag::I8
                                                   : ir::TypeTag::I64);
      continue;
    }
    if (operand.kind == ast::AsmOperandKind::InOut) {
      ++outputs;
    }
    // An unsuffixed integer literal reads at the register's width, so
    // `inout("rax") 1` needs no suffix; anything else is checked at
    // its own type and validated against the width below.
    const ast::ExprIdx root = asm_literal_root(ast, operand.value);
    std::optional<ir::TypeIdx> literal_expected;
    if (is_unsuffixed_int_literal(root)) {
      const ir::TypeTag want = bits == 32   ? ir::TypeTag::I32
                               : bits == 16 ? ir::TypeTag::I16
                               : bits == 8  ? ir::TypeTag::I8
                                            : ir::TypeTag::I64;
      literal_expected = builder.primitive(want);
    }
    const ir::TypeIdx type = check_expr(
        module, operand.value,
        literal_expected.has_value() ? &literal_expected.value() : nullptr);
    if (operand.kind == ast::AsmOperandKind::InOut && !is_error(type)) {
      output_type = type;
    }
    if (is_error(type)) {
      continue;
    }
    const ir::TypeTag tag = tag_of(type);
    bool fits = false;
    if (ir::is_integer_type(tag)) {
      fits = ir::integer_bits(tag, width) == bits;
      if (!fits) {
        const u32 index = bag.emit<i18n::Key::AnalyzerAsmWrongWidth>(
            DiagCode::BadAsm, operand.span, operand.reg, static_cast<u32>(bits),
            static_cast<u32>(ir::integer_bits(tag, width)));
        (void)index;
      }
    } else if (ir::is_pointer_type(tag)) {
      fits = bits == (width == ir::PointerWidth::W64 ? 64u : 32u);
      if (!fits) {
        const u32 index = bag.emit<i18n::Key::AnalyzerAsmWrongWidth>(
            DiagCode::BadAsm, operand.span, operand.reg, static_cast<u32>(bits),
            width == ir::PointerWidth::W64 ? 64u : 32u);
        (void)index;
      }
    } else {
      const u32 index = bag.emit<i18n::Key::AnalyzerAsmOperandNotInteger>(
          DiagCode::BadAsm, operand.span, operand.reg, pretty_tag(tag));
      (void)index;
    }
  }
  if (outputs > 1) {
    const u32 index = bag.emit<i18n::Key::AnalyzerAsmMultipleOutputs>(
        DiagCode::BadAsm, node.span);
    (void)index;
  }

  for (const ast::Ident& clobber : asm_expr.clobbers) {
    if (clobber.name == "memory") {
      if (!note_used("memory")) {
        duplicate("memory", clobber.span);
      }
      continue;
    }
    const ir::AsmRegister* known = ir::find_asm_register(clobber.name);
    if (known == nullptr) {
      const u32 index = bag.emit<i18n::Key::AnalyzerAsmUnknownClobber>(
          DiagCode::BadAsm, clobber.span, clobber.name);
      (void)index;
      continue;
    }
    if (!note_used(clobber.name)) {
      duplicate(clobber.name, clobber.span);
    }
  }

  const ir::TypeIdx result =
      outputs == 1 ? output_type : builder.primitive(ir::TypeTag::Void);
  if (expected != nullptr) {
    return unify(*expected, result, node.span, "asm");
  }
  return result;
}

ir::TypeIdx Checker::check_range(u32 module,
                                 ast::ExprIdx expr,
                                 const ir::TypeIdx* expected) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprRange& range = node.payload.get<ast::ExprRange>();
  ir::TypeIdx hint = error_type();
  const ir::TypeIdx* endpoint_expected = nullptr;
  if (expected != nullptr) {
    ir::TypeIdx element = error_type();
    if (range_element(*expected, element) && !is_error(element)) {
      hint = element;
      endpoint_expected = &hint;
    }
  }
  ir::TypeIdx start = error_type();
  if (range.start.is_valid()) {
    start = check_expr(module, range.start, endpoint_expected);
  }
  ir::TypeIdx end = error_type();
  if (range.end.is_valid()) {
    end = check_expr(module, range.end, endpoint_expected);
  }
  if (range.start.is_valid() && range.end.is_valid() && !is_error(start) &&
      !is_error(end) && !types_equal(start, end)) {
    if (is_integer_tag(tag_of(end)) && is_bare_int_literal(range.start)) {
      start = check_expr(module, range.start, &end);
    } else if (is_integer_tag(tag_of(start)) &&
               is_bare_int_literal(range.end)) {
      end = check_expr(module, range.end, &start);
    }
  }
  if (range.start.is_valid() && is_error(start)) {
    return error_type();
  }
  if (range.end.is_valid() && is_error(end)) {
    return error_type();
  }
  ir::TypeIdx element = error_type();
  if (range.start.is_valid()) {
    element = start;
  } else if (range.end.is_valid()) {
    element = end;
  } else {
    element = builder.primitive(ir::TypeTag::I32);
  }
  if (range.start.is_valid() && range.end.is_valid() &&
      !types_equal(start, end)) {
    const u32 diag = bag.emit<i18n::Key::AnalyzerRangeEndpointTypeMismatch>(
        DiagCode::TypeMismatch, node.span, pretty_tag(tag_of(start)),
        pretty_tag(tag_of(end)));
    (void)diag;
    return error_type();
  }
  NominalEntry* entry = builtin_nominal("Range");
  if (entry == nullptr) {
    const u32 diag = bag.emit<i18n::Key::AnalyzerRangeNeedsStdCore>(
        DiagCode::UnknownType, node.span);
    (void)diag;
    return error_type();
  }
  return instantiate_generic(nominal_index(entry), {element}, node.span);
}

bool Checker::range_element(ir::TypeIdx type, ir::TypeIdx& element) const {
  const GenericInstance* instance = generic_find(type_origin(type));
  if (instance == nullptr || instance->args.size() != 1) {
    return false;
  }
  const NominalEntry& entry = nominals[instance->nominal];
  if (entry.name != "Range") {
    return false;
  }
  element = instance->args[0];
  return true;
}

// `&a[run]`: a fixed array's run has no place of its own, so it never
// reaches `check_index`, which would reject the bare form. Checking
// the operands here lets the borrow name the run instead. A view is
// already a reference, so borrowing one has no place behind it and is
// rejected.
ir::TypeIdx Checker::check_borrow_of_index(u32 module,
                                           ast::ExprIdx expr,
                                           const ast::ExprBorrow& borrow,
                                           const ir::TypeIdx* expected) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprIndex& index =
      ast.exprs[borrow.inner].payload.get<ast::ExprIndex>();
  const diag::Span span = ast.exprs[borrow.inner].span;
  const ir::TypeIdx receiver = check_expr(module, index.receiver, nullptr);
  const ir::TypeIdx position = check_expr(module, index.index, nullptr);
  if (is_error(receiver) || is_error(position)) {
    return error_type();
  }
  ir::TypeIdx element = error_type();
  ir::TypeIdx pointee = error_type();
  if (range_element(position, element)) {
    bool unsized = false;
    pointee = check_run_index(receiver, element, nullptr, span, unsized);
    if (is_error(pointee)) {
      return error_type();
    }
    if (!unsized) {
      const u32 diag = bag.emit<i18n::Key::AnalyzerViewIsAlreadyReference>(
          DiagCode::InvalidOperation, span);
      (void)diag;
      return error_type();
    }
  } else {
    if (!is_error(index_nominal(receiver))) {
      pointee = check_spec_index(module, borrow.inner, receiver, position,
                                 index.index, nullptr, borrow.is_mut);
      if (is_error(pointee)) {
        return error_type();
      }
    } else {
      pointee =
          check_element_index(receiver, position, index.index, nullptr, span);
      if (is_error(pointee)) {
        return error_type();
      }
    }
  }
  // The operands were checked here rather than through `check_expr` on
  // the index, so record its own type for lowering.
  CheckedModule& checked = modules[module];
  checked.record_expr_type(borrow.inner, pointee, cur_inst);
  const ir::TypeIdx type = builder.reference_type(pointee, borrow.is_mut);
  if (expected != nullptr) {
    return unify(*expected, type, node.span, "borrow");
  }
  return type;
}

void Checker::check_cond(u32 module, ast::CondIdx cond, bool& binds) {
  const ast::Cond& node = ast.conds[cond];
  binds = false;
  if (node.is_pattern) {
    const ir::TypeIdx init = check_expr(module, node.init, nullptr);
    scopes.emplace_back();
    binds = true;
    // Resolution can turn a bare name into a binding, so ask for the
    // pattern's shape after binding rather than before it.
    bind_pattern(module, node.pattern, init);
    const ast::PatternKind condition_kind = ast.patterns[node.pattern].kind;
    if (condition_kind == ast::PatternKind::Ident ||
        condition_kind == ast::PatternKind::MutIdent ||
        condition_kind == ast::PatternKind::Wildcard) {
      const u32 index = bag.emit<i18n::Key::AnalyzerConditionAlwaysMatches>(
          DiagCode::InvalidOperation, ast.patterns[node.pattern].span);
      (void)index;
    }
    if (verify_comp_known && !comp_checked_in_scope(node.init) &&
        !expr_comp_known(module, node.init)) {
      const u32 index = bag.emit<i18n::Key::AnalyzerCompConditionInitializer>(
          DiagCode::NotCompKnown, ast.exprs[node.init].span);
      (void)index;
    }
    return;
  }
  const ir::TypeIdx boolean = builder.primitive(ir::TypeTag::I1);
  const ir::TypeIdx actual = check_expr(module, node.value, &boolean);
  unify(boolean, actual, ast.exprs[node.value].span, "condition");
  if (verify_comp_known && !comp_checked_in_scope(node.value) &&
      !expr_comp_known(module, node.value)) {
    const u32 index = bag.emit<i18n::Key::AnalyzerCompCondition>(
        DiagCode::NotCompKnown, ast.exprs[node.value].span);
    (void)index;
  }
}

ir::TypeIdx Checker::check_if(u32 module,
                              ast::ExprIdx expr,
                              const ir::TypeIdx* expected) {
  const ast::ExprNode& node = ast.exprs[expr];
  bool binds = false;
  check_cond(module, node.payload.get<ast::ExprIf>().cond, binds);
  const ir::TypeIdx then =
      check_block(module, node.payload.get<ast::ExprIf>().then_block, expected);
  if (binds) {
    scopes.pop_back();
  }
  if (!node.payload.get<ast::ExprIf>().else_block.is_valid()) {
    if (!is_void(then) && !is_error(then) && !is_never(then)) {
      const u32 index = bag.emit<i18n::Key::AnalyzerIfWithoutElse>(
          DiagCode::TypeMismatch, node.span);
      (void)index;
    }
    const ir::TypeIdx unit = builder.primitive(ir::TypeTag::Void);
    if (expected != nullptr) {
      return unify(*expected, unit, node.span, "if");
    }
    return unit;
  }
  const ir::TypeIdx otherwise =
      check_block(module, node.payload.get<ast::ExprIf>().else_block, expected);
  return unify(then, otherwise, node.span, "if branches");
}

// Exhaustiveness over the plan's bounded scope: bool and enum
// variants by enumeration, integer matches by wildcard (literal
// ranges cannot cover a full integer type), tuples and structs by
// wildcard or a matching constructor pattern.
void Checker::check_exhaustive(u32 module,
                               ir::TypeIdx scrutinee,
                               std::span<const ast::ExprMatchArm> arms,
                               diag::Span span) {
  (void)module;
  // The arms that always run: a guarded arm may not match, so it covers
  // nothing.
  const auto unguarded_rows = [&]() {
    std::vector<std::vector<ast::PatternIdx>> rows;
    for (const ast::ExprMatchArm& arm : arms) {
      if (!arm.guard.is_valid()) {
        rows.push_back({arm.pattern});
      }
    }
    return rows;
  };
  // The scrutinee is the only column the rows are checked against.
  const std::span<const ir::TypeIdx> column(&scrutinee, 1);
  bool wildcard = false;
  std::vector<bool> covered_bool{false, false};
  // A guarded arm may not match, so it covers nothing: the match
  // still needs an unconditional arm for every case.
  for (const ast::ExprMatchArm& arm : arms) {
    if (arm.guard.is_valid()) {
      continue;
    }
    if (pattern_is_wildcard(scrutinee, arm.pattern)) {
      wildcard = true;
    }
    collect_bool_literals(arm.pattern, covered_bool);
  }
  if (wildcard) {
    return;
  }
  const ir::TypeTag tag = tag_of(scrutinee);
  if (tag == ir::TypeTag::I1) {
    if (!covered_bool[0] || !covered_bool[1]) {
      const u32 index = bag.emit<i18n::Key::AnalyzerMatchMissingVariant>(
          DiagCode::NonExhaustiveMatch, span,
          !covered_bool[0] ? "true" : "false");
      (void)index;
    }
    return;
  }
  if (tag == ir::TypeTag::Enum) {
    const ir::EnumType& enum_type =
        builder.enum_types()[builder.types()[scrutinee].as_enum()];
    // Find the declaring nominal for variant names.
    const ast::ItemNode* decl = nullptr;
    ast::ItemIdx enum_item = ast::ItemIdx::invalid();
    const auto declaring = nominal_by_type_.find(scrutinee.idx);
    if (declaring != nominal_by_type_.end()) {
      const ast::ItemNode& candidate =
          ast.items[nominals[declaring->second].item];
      if (candidate.kind == ast::ItemKind::Enum) {
        decl = &candidate;
        enum_item = nominals[declaring->second].item;
      }
    }
    if (decl == nullptr) {
      // Generic instantiations share their nominal's declaration, which the
      // instance the type names holds; this asked every instance in the
      // package which one it was.
      if (const GenericInstance* instance = generic_find(scrutinee)) {
        const ast::ItemNode& candidate =
            ast.items[nominals[instance->nominal].item];
        if (candidate.kind == ast::ItemKind::Enum) {
          decl = &candidate;
          enum_item = nominals[instance->nominal].item;
        }
      }
      if (decl == nullptr) {
        return;
      }
    }
    std::vector<bool> covered(static_cast<usize>(enum_type.variants.size()),
                              false);
    const std::span<const ast::ItemEnumVariant> variants =
        decl->payload.get<ast::ItemEnum>().variants;
    for (const ast::ExprMatchArm& arm : arms) {
      if (arm.guard.is_valid()) {
        continue;
      }
      mark_variant_covered(arm.pattern, enum_item, variants, covered);
    }
    for (usize i = 0; i < covered.size(); ++i) {
      if (!covered[i]) {
        const u32 index = bag.emit<i18n::Key::AnalyzerMatchNotCovered>(
            DiagCode::NonExhaustiveMatch, span, variants[i].name.name);
        (void)index;
        return;
      }
    }
    // Every variant has an arm, but a payload of one may not:
    // `Some(Some(v))` and `None` leave `Some(None)` with no arm.
    if (!patterns_cover(column, unguarded_rows())) {
      const u32 index = bag.emit<i18n::Key::AnalyzerMatchNotExhaustive>(
          DiagCode::NonExhaustiveMatch, span);
      (void)index;
    }
    return;
  }
  if (is_integer_tag(tag)) {
    const u32 index = bag.emit<i18n::Key::AnalyzerMatchNotExhaustiveInteger>(
        DiagCode::NonExhaustiveMatch, span);
    (void)index;
    return;
  }
  if (tag == ir::TypeTag::Tuple) {
    bool has_tuple = false;
    for (const ast::ExprMatchArm& arm : arms) {
      if (arm.guard.is_valid()) {
        continue;
      }
      if (ast.patterns[arm.pattern].kind == ast::PatternKind::Tuple &&
          !ast.patterns[arm.pattern].payload.tuple.path.is_valid()) {
        has_tuple = true;
        break;
      }
    }
    // A tuple pattern names the shape; its elements still have to cover
    // every value, which the row check decides.
    if (has_tuple && patterns_cover(column, unguarded_rows())) {
      return;
    }
    const u32 index = bag.emit<i18n::Key::AnalyzerMatchNotExhaustiveTuple>(
        DiagCode::NonExhaustiveMatch, span);
    (void)index;
    return;
  }
  if (tag == ir::TypeTag::Struct) {
    bool has_struct = false;
    for (const ast::ExprMatchArm& arm : arms) {
      if (arm.guard.is_valid()) {
        continue;
      }
      if (ast.patterns[arm.pattern].kind == ast::PatternKind::Struct) {
        has_struct = true;
        break;
      }
    }
    if (has_struct && patterns_cover(column, unguarded_rows())) {
      return;
    }
    const u32 index = bag.emit<i18n::Key::AnalyzerMatchNotExhaustiveStruct>(
        DiagCode::NonExhaustiveMatch, span);
    (void)index;
    return;
  }
  const u32 index = bag.emit<i18n::Key::AnalyzerMatchNotExhaustive>(
      DiagCode::NonExhaustiveMatch, span);
  (void)index;
}

bool Checker::pattern_is_wildcard(ir::TypeIdx type, ast::PatternIdx pattern) {
  if (!pattern.is_valid()) {
    return true;
  }
  switch (ast.patterns[pattern].kind) {
    case ast::PatternKind::Wildcard:
    case ast::PatternKind::MutIdent: return true;
    case ast::PatternKind::Ident: {
      // A bare name that spells a fieldless variant is a constructor:
      // `match e { A => ... }` leaves `B` with no arm.
      if (tag_of(type) == ir::TypeTag::Enum &&
          spells_fieldless_variant(
              type, ast.patterns[pattern].payload.ident.name.name)) {
        return false;
      }
      return true;
    }
    case ast::PatternKind::Name: {
      const ast::PathIdx path = ast.patterns[pattern].payload.name.path;
      if (tag_of(type) == ir::TypeTag::Enum &&
          spells_fieldless_variant(type,
                                   ast.paths[path].segments.back().name)) {
        return false;
      }
      return true;
    }
    case ast::PatternKind::Or: {
      for (ast::PatternIdx alt :
           ast.patterns[pattern].payload.or_pat.alternatives) {
        if (pattern_is_wildcard(type, alt)) {
          return true;
        }
      }
      return false;
    }
    default: return false;
  }
}

const ast::ItemNode* Checker::nominal_decl(ir::TypeIdx type,
                                           ast::ItemKind kind) {
  const auto at = [&](u32 nominal) -> const ast::ItemNode* {
    const ast::ItemNode& candidate = ast.items[nominals[nominal].item];
    return candidate.kind == kind ? &candidate : nullptr;
  };
  if (const auto declaring = nominal_by_type_.find(type.idx);
      declaring != nominal_by_type_.end()) {
    if (const ast::ItemNode* decl = at(declaring->second)) {
      return decl;
    }
  }
  // A generic instance shares its nominal's declaration, which the
  // instance the type names holds.
  if (const GenericInstance* instance = generic_find(type)) {
    if (const ast::ItemNode* decl = at(instance->nominal)) {
      return decl;
    }
  }
  // A field or a payload copies the type node, so the index the nominal
  // registered is not the one the copy carries: the shape both point at
  // is.
  const ir::TypeTag tag = tag_of(type);
  if (tag != ir::TypeTag::Enum && tag != ir::TypeTag::Struct) {
    return nullptr;
  }
  const auto same_shape = [&](ir::TypeIdx other) {
    if (!other.is_valid() || tag_of(other) != tag) {
      return false;
    }
    return tag == ir::TypeTag::Enum ? builder.types()[other].as_enum() ==
                                          builder.types()[type].as_enum()
                                    : builder.types()[other].as_struct() ==
                                          builder.types()[type].as_struct();
  };
  // A payload copy of an instance shares the instance's tables, so the
  // shape finds the instance even when the copy's own index does not.
  for (const GenericInstance& instance : generic_instances) {
    if (same_shape(instance.type)) {
      if (const ast::ItemNode* decl = at(instance.nominal)) {
        return decl;
      }
    }
  }
  for (const NominalEntry& entry : nominals) {
    if (same_shape(entry.type)) {
      if (const ast::ItemNode* decl = at(nominal_index(&entry))) {
        return decl;
      }
    }
  }
  return nullptr;
}

std::span<const ast::ItemEnumVariant> Checker::enum_variants(ir::TypeIdx type) {
  const ast::ItemNode* decl = nominal_decl(type, ast::ItemKind::Enum);
  if (decl == nullptr) {
    return {};
  }
  return decl->payload.get<ast::ItemEnum>().variants;
}

bool Checker::spells_fieldless_variant(ir::TypeIdx type,
                                       std::string_view name) {
  const std::span<const ast::ItemEnumVariant> variants = enum_variants(type);
  if (variants.size() <= INDEX_MIN) {
    for (const ast::ItemEnumVariant& variant : variants) {
      if (variant.fields.empty() && variant.name.name == name) {
        return true;
      }
    }
    return false;
  }
  const auto [entry, inserted] = fieldless_names_by_type_.try_emplace(type.idx);
  if (inserted) {
    for (const ast::ItemEnumVariant& variant : variants) {
      if (variant.fields.empty()) {
        entry->second.insert(variant.name.name);
      }
    }
  }
  return entry->second.contains(name);
}

std::span<const ast::ItemStructField> Checker::struct_fields(ir::TypeIdx type) {
  const ast::ItemNode* decl = nominal_decl(type, ast::ItemKind::Struct);
  if (decl == nullptr) {
    return {};
  }
  return decl->payload.get<ast::ItemStruct>().fields;
}

bool Checker::patterns_cover(std::span<const ir::TypeIdx> types,
                             std::vector<std::vector<ast::PatternIdx>> rows) {
  if (types.empty()) {
    return !rows.empty();
  }
  if (rows.empty()) {
    return false;
  }
  // A column whose type is a type parameter cannot be reasoned about:
  // the parameter stands for a type the body has not been specialized
  // against, so the arms may well cover it. Leaving it
  // alone is the answer that does not refuse a correct program.
  for (const ir::TypeIdx type : types) {
    if (type.is_valid() &&
        builder.types()[type.idx].tag == ir::TypeTag::Param) {
      return true;
    }
  }
  // An or-pattern covers exactly what its alternatives do, so each
  // alternative becomes a row of its own.
  {
    std::vector<std::vector<ast::PatternIdx>> split;
    split.reserve(rows.size());
    for (std::vector<ast::PatternIdx>& row : rows) {
      if (row.empty()) {
        continue;
      }
      if (!row[0].is_valid() ||
          ast.patterns[row[0]].kind != ast::PatternKind::Or) {
        split.push_back(std::move(row));
        continue;
      }
      for (ast::PatternIdx alt :
           ast.patterns[row[0]].payload.or_pat.alternatives) {
        std::vector<ast::PatternIdx> copy = row;
        copy[0] = alt;
        split.push_back(std::move(copy));
      }
    }
    rows = std::move(split);
  }
  if (rows.empty()) {
    return false;
  }
  // A row of wildcards covers every value, whatever the columns hold.
  // It is also what ends the descent on a type that contains itself: a
  // wildcard row stays one through every specialization.
  for (const std::vector<ast::PatternIdx>& row : rows) {
    bool all_wild = true;
    for (usize i = 0; i < types.size(); ++i) {
      if (i >= row.size() || !pattern_is_wildcard(types[i], row[i])) {
        all_wild = false;
        break;
      }
    }
    if (all_wild) {
      return true;
    }
  }

  // An invalid pattern index is a wildcard the caller asks for.
  const ast::PatternIdx kwild = ast::PatternIdx::invalid();
  const auto tails = [](const std::vector<ast::PatternIdx>& row) {
    return std::vector<ast::PatternIdx>(row.begin() + 1, row.end());
  };
  const auto with = [](std::vector<ast::PatternIdx> args,
                       std::vector<ast::PatternIdx> tail) {
    args.insert(args.end(), tail.begin(), tail.end());
    return args;
  };
  const auto wild_args = [&](usize count) {
    return std::vector<ast::PatternIdx>(count, kwild);
  };
  // The name a constructor pattern spells, when its shape allows one.
  const auto ctor_name = [&](ast::PatternIdx pattern) -> std::string_view {
    const ast::PatternNode& node = ast.patterns[pattern];
    if (node.kind == ast::PatternKind::Ident) {
      return node.payload.ident.name.name;
    }
    if (node.kind == ast::PatternKind::Tuple &&
        node.payload.tuple.path.is_valid() &&
        !ast.paths[node.payload.tuple.path].segments.empty()) {
      return ast.paths[node.payload.tuple.path].segments.back().name;
    }
    if (node.kind == ast::PatternKind::Struct &&
        node.payload.strukt.path.is_valid() &&
        !ast.paths[node.payload.strukt.path].segments.empty()) {
      return ast.paths[node.payload.strukt.path].segments.back().name;
    }
    return {};
  };

  const ir::TypeIdx head = types[0];
  // Every arm below asks whether a row's head pattern is a wildcard, and the
  // enum arm asks it once per variant. One pass over the rows answers the
  // question for all of them.
  std::vector<u8> row_wild;
  row_wild.reserve(rows.size());
  for (const std::vector<ast::PatternIdx>& row : rows) {
    row_wild.push_back(static_cast<u8>(pattern_is_wildcard(head, row[0])));
  }
  const std::span<const ir::TypeIdx> rest = types.subspan(1);
  const ir::TypeTag tag = tag_of(head);
  switch (tag) {
    case ir::TypeTag::Never:
      // Uninhabited: no value reaches an arm, so no arm is missing.
      return true;
    case ir::TypeTag::I1: {
      for (usize value = 0; value < 2; ++value) {
        std::vector<std::vector<ast::PatternIdx>> next;
        next.reserve(rows.size());
        for (usize r = 0; r < rows.size(); ++r) {
          const std::vector<ast::PatternIdx>& row = rows[r];
          if (row_wild[r] != 0) {
            next.push_back(tails(row));
            continue;
          }
          const ast::PatternNode& node = ast.patterns[row[0]];
          if (node.kind != ast::PatternKind::Literal) {
            // A shape a bool does not have: read it as a wildcard rather
            // than claim the value has no arm.
            next.push_back(tails(row));
            continue;
          }
          const ast::Literal& literal =
              ast.literals[node.payload.literal.value];
          if (literal.kind != ast::LiteralKind::Bool) {
            next.push_back(tails(row));
            continue;
          }
          if ((literal.spelling == "true" ? 0 : 1) == value) {
            next.push_back(tails(row));
          }
        }
        if (!patterns_cover(rest, std::move(next))) {
          return false;
        }
      }
      return true;
    }
    case ir::TypeTag::Enum: {
      const std::span<const ast::ItemEnumVariant> variants =
          enum_variants(head);
      const ir::EnumType& enum_type =
          builder.enum_types()[builder.types()[head].as_enum()];
      if (variants.empty() || variants.size() != enum_type.variants.size()) {
        return true;
      }
      // The name a row's pattern spells is the same under every variant.
      std::vector<std::string_view> row_ctor;
      row_ctor.reserve(rows.size());
      for (const std::vector<ast::PatternIdx>& row : rows) {
        row_ctor.push_back(ctor_name(row[0]));
      }
      // A wide match over a wide enum walks every row once per variant.
      // Each row names one variant, so the rows are sorted under the
      // variant they name once, and each variant then reads only its own.
      const bool indexed = rows.size() > INDEX_MIN;
      std::vector<u32> start;
      std::vector<u32> order;
      if (indexed) {
        std::unordered_map<std::string_view, u32> variant_slot;
        variant_slot.reserve(variants.size());
        for (usize v = 0; v < variants.size(); ++v) {
          variant_slot.emplace(variants[v].name.name, static_cast<u32>(v));
        }
        const u32 unnamed = static_cast<u32>(variants.size());
        // A row naming something no variant here spells is read for no
        // variant at all, the way the scan below drops it.
        const u32 unknown = unnamed + 1;
        std::vector<u32> bucket(rows.size(), unknown);
        start.assign(variants.size() + 3, 0);
        for (usize r = 0; r < rows.size(); ++r) {
          if (row_wild[r] != 0 || row_ctor[r].empty()) {
            bucket[r] = unnamed;
          } else {
            const auto found = variant_slot.find(row_ctor[r]);
            if (found != variant_slot.end()) {
              bucket[r] = found->second;
            }
          }
          ++start[bucket[r] + 1];
        }
        for (usize slot = 0; slot + 1 < start.size(); ++slot) {
          start[slot + 1] += start[slot];
        }
        order.resize(rows.size());
        std::vector<u32> fill(start.begin(), start.end() - 1);
        for (usize r = 0; r < rows.size(); ++r) {
          order[fill[bucket[r]]++] = static_cast<u32>(r);
        }
      }
      for (usize index = 0; index < variants.size(); ++index) {
        const ir::TypeIdxRange fields =
            builder.enum_variant_types()[enum_type.variants[index]].fields;
        const usize arity = static_cast<usize>(fields.size());
        std::vector<ir::TypeIdx> columns;
        for (ir::TypeIdx field : fields) {
          columns.push_back(field);
        }
        std::vector<std::vector<ast::PatternIdx>> next;
        next.reserve(rows.size());
        const std::string_view variant_name = variants[index].name.name;
        // A row that names nothing, and a row that names this variant,
        // are the rows this variant reads.
        const auto wild_row = [&](usize r) {
          next.push_back(with(wild_args(arity), tails(rows[r])));
        };
        const auto named_row = [&](usize r) {
          std::vector<ast::PatternIdx> tail = tails(rows[r]);
          std::vector<ast::PatternIdx> args;
          const ast::PatternNode& node = ast.patterns[rows[r][0]];
          if (node.kind == ast::PatternKind::Tuple) {
            for (ast::PatternIdx element : node.payload.tuple.elements) {
              args.push_back(element);
            }
          } else if (node.kind == ast::PatternKind::Struct) {
            for (const ast::FieldPattern& field : node.payload.strukt.fields) {
              args.push_back(field.pattern);
            }
          }
          if (args.size() != arity) {
            args = wild_args(arity);
          }
          next.push_back(with(std::move(args), std::move(tail)));
        };
        if (!indexed) {
          for (usize r = 0; r < rows.size(); ++r) {
            if (row_wild[r] != 0 || row_ctor[r].empty()) {
              wild_row(r);
              continue;
            }
            if (!base::same_name(row_ctor[r], variant_name)) {
              continue;
            }
            named_row(r);
          }
        } else {
          // Both runs ascend by row, so the merge keeps the rows in the
          // order the match lists them.
          usize rest_at = start[variants.size()];
          const usize rest_end = start[variants.size() + 1];
          usize matched_at = start[index];
          const usize matched_end = start[index + 1];
          while (rest_at < rest_end || matched_at < matched_end) {
            if (matched_at >= matched_end ||
                (rest_at < rest_end && order[rest_at] < order[matched_at])) {
              wild_row(order[rest_at++]);
            } else {
              named_row(order[matched_at++]);
            }
          }
        }
        columns.insert(columns.end(), rest.begin(), rest.end());
        if (!patterns_cover(std::move(columns), std::move(next))) {
          return false;
        }
      }
      return true;
    }
    case ir::TypeTag::Tuple:
    case ir::TypeTag::Struct: {
      // One constructor: every row that matches contributes its fields,
      // in declaration order, and the recursion covers them the way a
      // variant's payload is covered.
      std::vector<ir::TypeIdx> columns;
      if (tag == ir::TypeTag::Tuple) {
        for (ir::TypeIdx element :
             builder.tuple_types()[builder.types()[head].as_tuple()].elements) {
          columns.push_back(element);
        }
      } else {
        for (ir::TypeIdx field :
             builder.struct_types()[builder.types()[head].as_struct()].fields) {
          columns.push_back(field);
        }
      }
      const usize arity = columns.size();
      const std::span<const ast::ItemStructField> fields =
          tag == ir::TypeTag::Struct ? struct_fields(head)
                                     : std::span<const ast::ItemStructField>{};
      std::vector<std::vector<ast::PatternIdx>> next;
      next.reserve(rows.size());
      for (usize r = 0; r < rows.size(); ++r) {
        const std::vector<ast::PatternIdx>& row = rows[r];
        if (row_wild[r] != 0) {
          next.push_back(with(wild_args(arity), tails(row)));
          continue;
        }
        const ast::PatternNode& node = ast.patterns[row[0]];
        std::vector<ast::PatternIdx> args;
        if (node.kind == ast::PatternKind::Tuple && tag == ir::TypeTag::Tuple) {
          for (ast::PatternIdx element : node.payload.tuple.elements) {
            args.push_back(element);
          }
        } else if (node.kind == ast::PatternKind::Struct &&
                   tag == ir::TypeTag::Struct && !fields.empty()) {
          for (const ast::ItemStructField& field : fields) {
            ast::PatternIdx bound = kwild;
            for (const ast::FieldPattern& candidate :
                 node.payload.strukt.fields) {
              if (candidate.name.name == field.name.name) {
                bound = candidate.pattern;
                break;
              }
            }
            args.push_back(bound);
          }
        } else {
          args = wild_args(arity);
        }
        if (args.size() != arity) {
          args = wild_args(arity);
        }
        next.push_back(with(std::move(args), tails(row)));
      }
      columns.insert(columns.end(), rest.begin(), rest.end());
      return patterns_cover(std::move(columns), std::move(next));
    }
    case ir::TypeTag::Ref:
    case ir::TypeTag::MutRef: {
      const ir::TypeIdx pointee =
          builder.ref_types()[builder.types()[head].as_ref()].pointee;
      std::vector<std::vector<ast::PatternIdx>> next;
      next.reserve(rows.size());
      for (usize r = 0; r < rows.size(); ++r) {
        const std::vector<ast::PatternIdx>& row = rows[r];
        ast::PatternIdx inner = kwild;
        if (row_wild[r] == 0 &&
            ast.patterns[row[0]].kind == ast::PatternKind::Ref) {
          inner = ast.patterns[row[0]].payload.ref.inner;
        }
        std::vector<ast::PatternIdx> args{inner};
        next.push_back(with(std::move(args), tails(row)));
      }
      std::vector<ir::TypeIdx> columns{pointee};
      columns.insert(columns.end(), rest.begin(), rest.end());
      return patterns_cover(std::move(columns), std::move(next));
    }
    default: {
      // Values with no constructor patterns: only a wildcard covers the
      // column, and a column with none is a hole.
      std::vector<std::vector<ast::PatternIdx>> next;
      next.reserve(rows.size());
      for (usize r = 0; r < rows.size(); ++r) {
        if (row_wild[r] != 0) {
          next.push_back(tails(rows[r]));
        }
      }
      if (next.empty()) {
        return false;
      }
      return patterns_cover(rest, std::move(next));
    }
  }
}

void Checker::collect_bool_literals(ast::PatternIdx pattern,
                                    std::vector<bool>& covered) const {
  switch (ast.patterns[pattern].kind) {
    case ast::PatternKind::Literal: {
      const ast::Literal& value =
          ast.literals[ast.patterns[pattern].payload.literal.value];
      if (value.kind == ast::LiteralKind::Bool) {
        covered[value.spelling == "true" ? 0 : 1] = true;
      }
      return;
    }
    case ast::PatternKind::Or: {
      for (ast::PatternIdx alt :
           ast.patterns[pattern].payload.or_pat.alternatives) {
        collect_bool_literals(alt, covered);
      }
      return;
    }
    default: return;
  }
}

u32 Checker::variant_index_of_indexed(
    ast::ItemIdx item,
    std::span<const ast::ItemEnumVariant> variants,
    std::string_view name) {
  const auto [entry, inserted] = variant_names_by_item_.try_emplace(item.idx);
  if (inserted) {
    entry->second.reserve(variants.size());
    for (u32 i = 0; i < static_cast<u32>(variants.size()); ++i) {
      entry->second.emplace(variants[i].name.name, i);
    }
  }
  const auto found = entry->second.find(name);
  return found == entry->second.end() ? base::INVALID_IDX : found->second;
}

void Checker::mark_variant_covered(
    ast::PatternIdx pattern,
    ast::ItemIdx item,
    std::span<const ast::ItemEnumVariant> variants,
    std::vector<bool>& covered) {
  const ast::PatternNode& node = ast.patterns[pattern];
  switch (node.kind) {
    case ast::PatternKind::Ident: {
      for (usize i = 0; i < covered.size(); ++i) {
        if (variants[i].name.name == node.payload.ident.name.name &&
            variants[i].fields.empty()) {
          covered[i] = true;
          return;
        }
      }
      return;
    }
    case ast::PatternKind::Name: {
      const ast::PathIdx path = node.payload.name.path;
      const std::string_view name = ast.paths[path].segments.back().name;
      const u32 index = variant_index_of(item, variants, name);
      if (index != base::INVALID_IDX) {
        covered[index] = true;
      }
      return;
    }
    case ast::PatternKind::Tuple: {
      if (!node.payload.tuple.path.is_valid() ||
          ast.paths[node.payload.tuple.path].segments.empty()) {
        return;
      }
      const std::string_view name =
          ast.paths[node.payload.tuple.path].segments.back().name;
      const u32 index = variant_index_of(item, variants, name);
      if (index != base::INVALID_IDX) {
        covered[index] = true;
      }
      return;
    }
    case ast::PatternKind::Or: {
      for (ast::PatternIdx alt : node.payload.or_pat.alternatives) {
        mark_variant_covered(alt, item, variants, covered);
      }
      return;
    }
    default: return;
  }
}

ir::TypeIdx Checker::check_match(u32 module,
                                 ast::ExprIdx expr,
                                 const ir::TypeIdx* expected) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprIdx scrutinee_expr =
      node.payload.get<ast::ExprMatch>().scrutinee;
  const ir::TypeIdx scrutinee = check_expr(module, scrutinee_expr, nullptr);
  if (verify_comp_known && !comp_checked_in_scope(scrutinee_expr) &&
      !expr_comp_known(module, scrutinee_expr)) {
    const u32 index = bag.emit<i18n::Key::AnalyzerCompMatchScrutinee>(
        DiagCode::NotCompKnown, ast.exprs[scrutinee_expr].span);
    (void)index;
  }
  ir::TypeIdx result = error_type();
  bool first = true;
  for (const ast::ExprMatchArm& arm : node.payload.get<ast::ExprMatch>().arms) {
    scopes.emplace_back();
    // A scrutinee that failed to type still binds its arms' names: they
    // are what the body refers to, and reporting each use again says
    // nothing the first diagnostic did not.
    if (is_error(scrutinee)) {
      bind_error_idents(module, arm.pattern);
    } else {
      // A value pattern against a reference scrutinee reads through it:
      // the reference is peeled and the bindings name what it points at.
      ir::TypeIdx pattern_ty = scrutinee;
      bool pattern_by_ref = reads_through_ref(scrutinee_expr);
      const ir::TypeTag tag = tag_of(pattern_ty);
      if (!pattern_by_ref &&
          ast.patterns[arm.pattern].kind != ast::PatternKind::Ref &&
          (tag == ir::TypeTag::Ref || tag == ir::TypeTag::MutRef)) {
        pattern_ty =
            builder.ref_types()[builder.types()[pattern_ty].as_ref()].pointee;
        pattern_by_ref = true;
      }
      const bool saved_mut_ref = bind_mut_ref_;
      bind_mut_ref_ = tag == ir::TypeTag::MutRef;
      const bool refutable =
          bind_pattern(module, arm.pattern, pattern_ty, pattern_by_ref);
      bind_mut_ref_ = saved_mut_ref;
      // The `for` desugar marks its `Some` arm: the item pattern must
      // match every item, so a refutable one is an error here rather
      // than a filter. Hand-written matches keep lowering's verdict.
      if (refutable && ast.patterns[arm.pattern].for_pattern) {
        const u32 index = bag.emit<i18n::Key::AnalyzerRefutablePatternInFor>(
            DiagCode::RefutableLet, ast.patterns[arm.pattern].span);
        (void)index;
      }
    }
    if (arm.guard.is_valid()) {
      // The guard sees the arm's bindings, so it is checked in the
      // arm scope and must be a bool.
      const ir::TypeIdx boolean = builder.primitive(ir::TypeTag::I1);
      const ir::TypeIdx guard = check_expr(module, arm.guard, &boolean);
      unify(boolean, guard, ast.exprs[arm.guard].span, "match guard");
    }
    const ir::TypeIdx body = check_expr(module, arm.body, expected);
    scopes.pop_back();
    if (first) {
      result = body;
      first = false;
    } else {
      result = unify(result, body, ast.exprs[arm.body].span, "match arms");
    }
  }
  if (!is_error(scrutinee)) {
    // The arm patterns peel a reference scrutinee, so exhaustiveness
    // reads the type they do.
    ir::TypeIdx exhaustive_ty = scrutinee;
    const ir::TypeTag tag = tag_of(exhaustive_ty);
    if ((tag == ir::TypeTag::Ref || tag == ir::TypeTag::MutRef) &&
        !node.payload.get<ast::ExprMatch>().arms.empty() &&
        ast.patterns[node.payload.get<ast::ExprMatch>().arms[0].pattern].kind !=
            ast::PatternKind::Ref) {
      exhaustive_ty =
          builder.ref_types()[builder.types()[exhaustive_ty].as_ref()].pointee;
    }
    check_exhaustive(module, exhaustive_ty,
                     node.payload.get<ast::ExprMatch>().arms, node.span);
  }
  if (expected != nullptr && !first) {
    return unify(*expected, result, node.span, "match");
  }
  return result;
}

void Checker::report_too_deep(diag::Span span) {
  if (reported_too_deep_) {
    return;
  }
  reported_too_deep_ = true;
  const u32 index = bag.emit<i18n::Key::AnalyzerNestingTooDeep>(
      DiagCode::TooDeep, span, nesting_.limit());
  (void)index;
}

ir::TypeIdx Checker::check_expr(u32 module,
                                ast::ExprIdx expr,
                                const ir::TypeIdx* expected) {
  // Every expression routes through here, so this one check bounds the
  // whole walk. The type is still recorded, so the table stays complete
  // and a later lookup of this expression finds an error rather than
  // nothing.
  const ir::TypeIdx type =
      nesting_.exhausted()
          ? (report_too_deep(ast.exprs[expr].span), error_type())
          : [&] {
              const base::NestingScope scope(nesting_);
              return check_expr_inner(module, expr, expected);
            }();
  CheckedModule& checked = modules[module];
  checked.record_expr_type(expr, type, cur_inst);
  return type;
}

ir::TypeIdx Checker::check_array(u32 module,
                                 ast::ExprIdx expr,
                                 const ir::TypeIdx* expected) {
  const ast::ExprNode& node = ast.exprs[expr];
  const ast::ExprArray& array = node.payload.get<ast::ExprArray>();
  u64 count = array.count;
  if (array.count_path.is_valid() &&
      !const_array_length(module, array.count_path, node.span, count)) {
    return error_type();
  }
  const ir::TypeIdx* element_expected = nullptr;
  ir::TypeIdx expected_element = error_type();
  u64 expected_count = 0;
  bool has_expected_count = false;
  if (expected != nullptr && tag_of(*expected) == ir::TypeTag::Array) {
    const ir::ArrayType shape =
        builder.array_types()[builder.types()[*expected].as_array()];
    expected_element = shape.element;
    element_expected = &expected_element;
    expected_count = shape.count;
    has_expected_count = true;
  }
  if (array.repeat.is_valid()) {
    const ir::TypeIdx element =
        check_expr(module, array.repeat, element_expected);
    if (!is_copy(element)) {
      // The repeat stores the one value it evaluated in every slot, so
      // an element that is not Copy would reach the array as many
      // owners of one value.
      const u32 index = bag.emit<i18n::Key::AnalyzerArrayRepeatNotCopy>(
          DiagCode::RepeatElementNotCopy, node.span);
      (void)index;
      return error_type();
    }
    if (has_expected_count && expected_count != count) {
      const u32 index = bag.emit<i18n::Key::AnalyzerArrayRepeatArity>(
          DiagCode::ArityError, node.span, expected_count, count);
      (void)index;
      return error_type();
    }
    const ir::TypeIdx type = builder.array_type(element, count);
    if (!check_type_size(type, node.span)) {
      return error_type();
    }
    if (expected != nullptr) {
      return unify(*expected, type, node.span, "array");
    }
    return type;
  }
  if (array.elements.empty()) {
    const u32 index = bag.emit<i18n::Key::AnalyzerArrayLiteralWithoutCount>(
        DiagCode::ArityError, node.span);
    (void)index;
    return error_type();
  }
  if (has_expected_count && expected_count != array.elements.size()) {
    const u32 index = bag.emit<i18n::Key::AnalyzerArrayArity>(
        DiagCode::ArityError, node.span, expected_count, array.elements.size());
    (void)index;
    return error_type();
  }
  ir::TypeIdx element = check_expr(module, array.elements[0], element_expected);
  for (usize i = 1; i < array.elements.size(); ++i) {
    const ir::TypeIdx next = check_expr(module, array.elements[i], &element);
    unify(element, next, ast.exprs[array.elements[i]].span, "array element");
  }
  const ir::TypeIdx type = builder.array_type(element, array.elements.size());
  if (!check_type_size(type, node.span)) {
    return error_type();
  }
  if (expected != nullptr) {
    return unify(*expected, type, node.span, "array");
  }
  return type;
}

ir::TypeIdx Checker::check_expr_inner(u32 module,
                                      ast::ExprIdx expr,
                                      const ir::TypeIdx* expected) {
  const ast::ExprNode& node = ast.exprs[expr];
  switch (node.kind) {
    case ast::ExprKind::Literal: {
      return check_literal(node.payload.get<ast::ExprLiteral>().value,
                           expected);
    }
    case ast::ExprKind::Path: {
      return check_path_expr(
          module, expr, node.payload.get<ast::ExprPath>().type_args,
          node.payload.get<ast::ExprPath>().idx, expected, node.span);
    }
    case ast::ExprKind::Struct: {
      return check_struct_expr(module, expr, expected);
    }
    case ast::ExprKind::Tuple: {
      const ast::ExprTuple& tuple = node.payload.get<ast::ExprTuple>();
      if (tuple.elements.empty()) {
        const ir::TypeIdx unit = builder.primitive(ir::TypeTag::Void);
        if (expected != nullptr) {
          return unify(*expected, unit, node.span, "unit");
        }
        return unit;
      }
      const ir::TupleType* expected_tuple = nullptr;
      ir::TupleType expected_copy;
      if (expected != nullptr && tag_of(*expected) == ir::TypeTag::Tuple) {
        expected_copy =
            builder.tuple_types()[builder.types()[*expected].as_tuple()];
        expected_tuple = &expected_copy;
      }
      std::vector<ir::TypeIdx> elements;
      elements.reserve(tuple.elements.size());
      for (usize i = 0; i < tuple.elements.size(); ++i) {
        const ir::TypeIdx* element_expected = nullptr;
        ir::TypeIdx element_type = error_type();
        if (expected_tuple != nullptr &&
            expected_tuple->elements.size() == tuple.elements.size()) {
          element_type = expected_tuple->elements[i];
          element_expected = &element_type;
        }
        elements.push_back(
            check_expr(module, tuple.elements[i], element_expected));
      }
      ir::TypeSeq seq;
      for (ir::TypeIdx element : elements) {
        // Origin-recorded like every other slot copy, so structural
        // equality sees through the contiguity copies.
        seq.push(storage_copy(element));
      }
      const ir::TypeIdx type = builder.tuple_type(seq.finish());
      if (!check_type_size(type, node.span)) {
        return error_type();
      }
      if (expected != nullptr) {
        return unify(*expected, type, node.span, "tuple");
      }
      return type;
    }
    case ast::ExprKind::Array: {
      return check_array(module, expr, expected);
    }
    case ast::ExprKind::Unary: {
      const ast::ExprUnary& unary = node.payload.get<ast::ExprUnary>();
      // A negated integer literal is checked as a negative magnitude:
      // the signed minimum fits even though its positive form does not.
      const bool literal_operand =
          ast.exprs[unary.inner].kind == ast::ExprKind::Literal;
      const bool negates_literal =
          unary.op == ast::UnaryOp::Neg && literal_operand &&
          ast.literals
                  [ast.exprs[unary.inner].payload.get<ast::ExprLiteral>().value]
                      .kind == ast::LiteralKind::Integer;
      if (negates_literal) {
        literal_negated_ = true;
      }
      // An unsuffixed literal takes the type the position names, and a
      // unary operator carries that name to its operand, so that the
      // digits read at the type the position claims rather than at the
      // default, which the result could not be unified with.
      const ir::TypeIdx* operand_expected = nullptr;
      if (expected != nullptr && literal_operand) {
        const ir::TypeTag wanted = tag_of(*expected);
        const bool carried =
            (unary.op == ast::UnaryOp::Neg &&
             (is_integer_tag(wanted) || is_float_tag(wanted))) ||
            (unary.op == ast::UnaryOp::BitNot && is_integer_tag(wanted)) ||
            (unary.op == ast::UnaryOp::Not && wanted == ir::TypeTag::I1);
        if (carried) {
          operand_expected = expected;
        }
      }
      const ir::TypeIdx inner =
          check_expr(module, unary.inner, operand_expected);
      if (negates_literal) {
        literal_negated_ = false;
      }
      if (is_error(inner)) {
        return error_type();
      }
      const ir::TypeTag tag = tag_of(inner);
      switch (node.payload.get<ast::ExprUnary>().op) {
        case ast::UnaryOp::Neg:
          if (is_integer_tag(tag) || is_float_tag(tag)) {
            if (expected != nullptr) {
              return unify(*expected, inner, node.span, "negation");
            }
            return inner;
          }
          if (operator_dispatch_tag(tag)) {
            return check_spec_arithmetic(module, expr, inner, "Neg", "neg", 1,
                                         expected);
          }
          break;
        case ast::UnaryOp::Not:
          if (tag == ir::TypeTag::I1) {
            if (expected != nullptr) {
              return unify(*expected, inner, node.span, "not");
            }
            return inner;
          }
          break;
        case ast::UnaryOp::BitNot:
          if (is_integer_tag(tag)) {
            if (expected != nullptr) {
              return unify(*expected, inner, node.span, "bitwise not");
            }
            return inner;
          }
          break;
      }
      const u32 index = bag.emit<i18n::Key::AnalyzerInvalidUnaryOperand>(
          DiagCode::InvalidOperation, node.span, pretty_tag(tag));
      (void)index;
      return error_type();
    }
    case ast::ExprKind::Borrow: {
      // Place-ness is a borrow-checking concern; here the
      // inner type only determines the reference shape.
      const ast::ExprBorrow& borrow = node.payload.get<ast::ExprBorrow>();
      // A value parameter is a compile-time value with no place, so
      // there is nothing to borrow.
      if (ast.exprs[borrow.inner].kind == ast::ExprKind::Path) {
        const ast::ExprPath& inner =
            ast.exprs[borrow.inner].payload.get<ast::ExprPath>();
        const std::span<const ast::Ident> segments =
            ast.paths[inner.idx].segments;
        if (segments.size() == 1 && lookup_local(segments[0].name) == nullptr &&
            value_param(segments[0].name) != nullptr) {
          const u32 index =
              bag.emit<i18n::Key::AnalyzerValueParameterHasNoAddress>(
                  DiagCode::InvalidOperation, segments[0].span,
                  segments[0].name);
          (void)index;
          return error_type();
        }
      }
      // A `const` item names no storage of its own, so a mutable
      // borrow that reaches one - through a field, an element, or a
      // dereference as well - would write to a temporary and vanish.
      // The shared form reads the value and is fine.
      if (borrow.is_mut) {
        ast::ExprIdx base = borrow.inner;
        for (;;) {
          const ast::ExprNode& at = ast.exprs[base];
          if (at.kind == ast::ExprKind::Field) {
            base = at.payload.get<ast::ExprField>().receiver;
          } else if (at.kind == ast::ExprKind::Index) {
            base = at.payload.get<ast::ExprIndex>().receiver;
          } else if (at.kind == ast::ExprKind::Deref) {
            base = at.payload.get<ast::ExprDeref>().inner;
          } else {
            break;
          }
        }
        if (ast.exprs[base].kind == ast::ExprKind::Path) {
          const ast::ExprPath& root =
              ast.exprs[base].payload.get<ast::ExprPath>();
          const std::span<const ast::Ident> segments =
              ast.paths[root.idx].segments;
          if (segments.size() == 1 &&
              lookup_local(segments[0].name) == nullptr) {
            const CheckedModule::StaticInfo* info = find_static(
                statics_index(), modules, tree, module, segments[0].name);
            if (info != nullptr && info->is_const) {
              const u32 index =
                  bag.emit<i18n::Key::AnalyzerNotAnAssignablePlace>(
                      DiagCode::BadAssignment, segments[0].span);
              (void)index;
              return error_type();
            }
          }
        }
      }
      if (ast.exprs[borrow.inner].kind == ast::ExprKind::Index) {
        return check_borrow_of_index(module, expr, borrow, expected);
      }
      const ir::TypeIdx pointee = check_expr(module, borrow.inner, nullptr);
      if (is_error(pointee)) {
        return error_type();
      }
      const ir::TypeIdx type = builder.reference_type(pointee, borrow.is_mut);
      if (expected != nullptr) {
        return unify(*expected, type, node.span, "borrow");
      }
      return type;
    }
    case ast::ExprKind::Deref: {
      // The place a reference addresses. Assignment through a shared
      // reference would need a second reference alive, so the
      // mutability of the operand is preserved. A raw pointer names
      // the same kind of place, but dereferencing one is an operation
      // the opt-in covers.
      const ir::TypeIdx inner =
          check_expr(module, node.payload.get<ast::ExprDeref>().inner, nullptr);
      if (is_error(inner)) {
        return error_type();
      }
      const ir::TypeTag tag = tag_of(inner);
      if (ir::is_raw_ptr_type(tag)) {
        require_unsafe(node.span, "Dereferencing a raw pointer");
      } else if (tag != ir::TypeTag::Ref && tag != ir::TypeTag::MutRef) {
        const u32 index = bag.emit<i18n::Key::AnalyzerCannotDereference>(
            DiagCode::InvalidOperation, node.span, pretty_tag(tag_of(inner)));
        (void)index;
        return error_type();
      }
      const ir::TypeIdx pointee =
          builder.ref_types()[builder.types()[inner.idx].as_ref()].pointee;
      if (expected != nullptr) {
        return unify(*expected, pointee, node.span, "dereference");
      }
      return pointee;
    }
    case ast::ExprKind::Binary: {
      if (node.payload.get<ast::ExprBinary>().op == ast::BinaryOp::And ||
          node.payload.get<ast::ExprBinary>().op == ast::BinaryOp::Or) {
        const ir::TypeIdx boolean = builder.primitive(ir::TypeTag::I1);
        const ir::TypeIdx left = check_expr(
            module, node.payload.get<ast::ExprBinary>().lhs, &boolean);
        const ir::TypeIdx right = check_expr(
            module, node.payload.get<ast::ExprBinary>().rhs, &boolean);
        unify(boolean, left,
              ast.exprs[node.payload.get<ast::ExprBinary>().lhs].span,
              "logical operand");
        unify(boolean, right,
              ast.exprs[node.payload.get<ast::ExprBinary>().rhs].span,
              "logical operand");
        if (expected != nullptr) {
          return unify(*expected, boolean, node.span, "logical");
        }
        return boolean;
      }
      const ir::TypeIdx operands =
          check_binary_operands(module, node.payload.get<ast::ExprBinary>().lhs,
                                node.payload.get<ast::ExprBinary>().rhs,
                                node.span, "binary", expected);
      if (is_error(operands)) {
        return error_type();
      }
      const ir::TypeTag tag = tag_of(operands);
      switch (node.payload.get<ast::ExprBinary>().op) {
        case ast::BinaryOp::Eq:
        case ast::BinaryOp::NotEq: {
          // What the backend can compare: integers (bool included),
          // floats, and thin addresses. A function value or an aggregate
          // has no comparison, and a reference to an unsized value is a
          // fat aggregate rather than a thin address, so the emitter has
          // no comparison for it either, wherever the operand holds it.
          if (holds_fat_reference(operands)) {
            const u32 index =
                bag.emit<i18n::Key::AnalyzerFatReferenceComparison>(
                    DiagCode::InvalidOperation, node.span);
            (void)index;
            return error_type();
          }
          // A tuple or array is comparable when its elements are:
          // the builtin comparison walks it element-wise.
          const bool comparable = is_builtin_comparable(operands);
          if (!comparable) {
            // A nominal type compares through the sealed `PartialEq`
            // spec ; `str` does too, byte comparison the core
            // project declares. Everything else has no comparison.
            if (operator_dispatch_tag(tag) || tag == ir::TypeTag::Str) {
              return check_spec_equality(module, expr, operands, expected);
            }
            break;
          }
          const ir::TypeIdx boolean = builder.primitive(ir::TypeTag::I1);
          if (expected != nullptr) {
            return unify(*expected, boolean, node.span, "comparison");
          }
          return boolean;
        }
        case ast::BinaryOp::Gt:
        case ast::BinaryOp::Lt:
        case ast::BinaryOp::GtEq:
        case ast::BinaryOp::LtEq:
          if (is_integer_tag(tag) || is_float_tag(tag)) {
            const ir::TypeIdx boolean = builder.primitive(ir::TypeTag::I1);
            if (expected != nullptr) {
              return unify(*expected, boolean, node.span, "comparison");
            }
            return boolean;
          }
          if (operator_dispatch_tag(tag) || tag == ir::TypeTag::Str) {
            return check_spec_ordering(module, expr, operands, expected);
          }
          break;
        case ast::BinaryOp::Add:
        case ast::BinaryOp::Sub:
        case ast::BinaryOp::Mul:
        case ast::BinaryOp::Div:
          if (is_integer_tag(tag) || is_float_tag(tag)) {
            if (expected != nullptr) {
              return unify(*expected, operands, node.span, "arithmetic");
            }
            return operands;
          }
          if (operator_dispatch_tag(tag)) {
            const ArithmeticNames names =
                arithmetic_names(node.payload.get<ast::ExprBinary>().op);
            return check_spec_arithmetic(module, expr, operands, names.spec,
                                         names.method, names.params, expected);
          }
          break;
        case ast::BinaryOp::Pow:
          // An integer exponent has one integer answer, which lowering
          // computes by repeated squaring. A nominal type reaches the
          // sealed `Pow` spec the way the other arithmetic does. A float
          // has a fractional answer no integer expansion produces, and
          // the operator stays undefined for it.
          if (is_integer_tag(tag)) {
            if (expected != nullptr) {
              return unify(*expected, operands, node.span, "arithmetic");
            }
            return operands;
          }
          if (tag == ir::TypeTag::Struct || tag == ir::TypeTag::Enum) {
            const ArithmeticNames names = arithmetic_names(ast::BinaryOp::Pow);
            return check_spec_arithmetic(module, expr, operands, names.spec,
                                         names.method, names.params, expected);
          }
          {
            const u32 index = bag.emit<i18n::Key::AnalyzerPowerTypeUnsupported>(
                DiagCode::InvalidOperation, node.span);
            (void)index;
          }
          return error_type();
        default:
          // Remainder and the bitwise and shift operators are
          // integer-only; a nominal remainder reaches the `Rem` spec.
          if (node.payload.get<ast::ExprBinary>().op == ast::BinaryOp::Mod &&
              operator_dispatch_tag(tag)) {
            const ArithmeticNames names =
                arithmetic_names(node.payload.get<ast::ExprBinary>().op);
            return check_spec_arithmetic(module, expr, operands, names.spec,
                                         names.method, names.params, expected);
          }
          if (is_integer_tag(tag)) {
            if (expected != nullptr) {
              return unify(*expected, operands, node.span, "arithmetic");
            }
            return operands;
          }
          break;
      }
      const u32 index = bag.emit<i18n::Key::AnalyzerInvalidBinaryOperand>(
          DiagCode::InvalidOperation, node.span, pretty_tag(tag));
      (void)index;
      return error_type();
    }
    case ast::ExprKind::Asm: {
      return check_asm(module, expr, expected);
    }
    case ast::ExprKind::Cast: {
      return check_cast(module, expr, expected);
    }
    case ast::ExprKind::Call: {
      return check_call(module, expr, expected);
    }
    case ast::ExprKind::MethodCall: {
      return check_method_call(module, expr, expected);
    }
    case ast::ExprKind::Field: {
      return check_field(module, expr, expected);
    }
    case ast::ExprKind::Index: {
      return check_index(module, expr, expected);
    }
    case ast::ExprKind::Question: {
      return check_question(module, expr, expected);
    }
    case ast::ExprKind::If: {
      if (node.payload.get<ast::ExprIf>().is_comp && comp_eval_depth == 0 &&
          !allow_comp_markers) {
        const u32 index = bag.emit<i18n::Key::AnalyzerCompMarkerContext>(
            DiagCode::InvalidComp, node.span);
        (void)index;
      }
      return check_if(module, expr, expected);
    }
    case ast::ExprKind::Match: {
      return check_match(module, expr, expected);
    }
    case ast::ExprKind::Loop: {
      if (node.payload.get<ast::ExprLoop>().is_comp && comp_eval_depth == 0 &&
          !allow_comp_markers) {
        const u32 index = bag.emit<i18n::Key::AnalyzerCompMarkerContext>(
            DiagCode::InvalidComp, node.span);
        (void)index;
      }
      const ir::TypeIdx unit = builder.primitive(ir::TypeTag::Void);
      // A `break` anywhere in the body may end the loop, so only a
      // body with none is known to run forever; that loop is `!`. A
      // `break` of a nested loop counts here too, which is safe and
      // only leaves a diverging outer loop unclaimed.
      const bool outer_break = loop_break_seen_;
      loop_break_seen_ = false;
      ++loop_depth;
      check_block(module, node.payload.get<ast::ExprLoop>().body, &unit);
      --loop_depth;
      const bool has_break = loop_break_seen_;
      loop_break_seen_ = outer_break || has_break;
      if (!has_break) {
        return builder.never_type();
      }
      if (expected != nullptr) {
        return unify(*expected, unit, node.span, "loop");
      }
      return unit;
    }
    case ast::ExprKind::While: {
      bool binds = false;
      check_cond(module, node.payload.get<ast::ExprWhile>().cond, binds);
      const ir::TypeIdx unit = builder.primitive(ir::TypeTag::Void);
      ++loop_depth;
      check_block(module, node.payload.get<ast::ExprWhile>().body, &unit);
      --loop_depth;
      if (binds) {
        scopes.pop_back();
      }
      if (expected != nullptr) {
        return unify(*expected, unit, node.span, "while");
      }
      return unit;
    }
    case ast::ExprKind::Block: {
      const ast::ExprBlock& block = node.payload.get<ast::ExprBlock>();
      // An `unsafe { ... }` block carries the opt-in for its statements;
      // the block's value and everything else is checked as usual.
      if (block.is_unsafe) {
        ++unsafe_depth;
      }
      ir::TypeIdx type = error_type();
      if (!block.is_comp) {
        type = check_block(module, block.block, expected);
      } else {
        ++comp_depth;
        ++comp_eval_depth;
        const bool was_verifying = verify_comp_known;
        verify_comp_known = true;
        type = check_block(module, block.block, expected);
        verify_comp_known = was_verifying;
        --comp_depth;
        --comp_eval_depth;
      }
      if (block.is_unsafe) {
        --unsafe_depth;
      }
      return type;
    }
    case ast::ExprKind::Return: {
      if (comp_depth > 0) {
        const u32 index = bag.emit<i18n::Key::AnalyzerReturnCrossesCompBlock>(
            DiagCode::InvalidComp, node.span);
        (void)index;
        return error_type();
      }
      if (!in_fn) {
        const u32 index = bag.emit<i18n::Key::AnalyzerReturnOutsideFunction>(
            DiagCode::BadReturn, node.span);
        (void)index;
        return error_type();
      }
      const std::optional<diag::Span> ret_origin =
          fn_ret_span.file != source::UNKNOWN_FILE
              ? std::optional<diag::Span>(fn_ret_span)
              : std::nullopt;
      if (!node.payload.get<ast::ExprReturn>().value.is_valid()) {
        fn_ret = unify(fn_ret, builder.primitive(ir::TypeTag::Void), node.span,
                       "return", ret_origin);
      } else {
        const ast::ExprIdx returned = node.payload.get<ast::ExprReturn>().value;
        // A return-position `fn()` declaration has no argument to bind
        // it: the value this `ret` names is the witness, and the
        // signature takes it from here. The anchor sticks
        // once named: a declared return type never drifts, while an
        // error slot takes the first return it sees so later returns
        // and the trailing value have something to meet. Only broken
        // declarations start erroneous, where the bag already holds
        // errors.
        if (!try_bind_own_fn_return(module, fn_ret, returned, node.span)) {
          const diag::Span saved_expected_span = expected_span;
          expected_span = fn_ret_span;
          const ir::TypeIdx value = check_expr(module, returned, &fn_ret);
          expected_span = saved_expected_span;
          if (is_error(fn_ret)) {
            fn_ret = unify(fn_ret, value, ast.exprs[returned].span, "return",
                           ret_origin);
          } else {
            unify(fn_ret, value, ast.exprs[returned].span, "return",
                  ret_origin);
          }
        }
      }
      return builder.never_type();
    }
    case ast::ExprKind::Break:
    case ast::ExprKind::Continue: {
      if (node.kind == ast::ExprKind::Break) {
        loop_break_seen_ = true;
      }
      if (loop_depth == 0) {
        if (node.kind == ast::ExprKind::Break) {
          const u32 index = bag.emit<i18n::Key::AnalyzerBreakOutsideLoop>(
              DiagCode::BreakOutsideLoop, node.span);
          (void)index;
        } else {
          const u32 index = bag.emit<i18n::Key::AnalyzerContinueOutsideLoop>(
              DiagCode::BreakOutsideLoop, node.span);
          (void)index;
        }
        return error_type();
      }
      return builder.never_type();
    }
    case ast::ExprKind::Range: {
      return check_range(module, expr, expected);
    }
    case ast::ExprKind::Closure: {
      return check_closure(module, expr, expected);
    }
  }
}

ir::TypeIdx Checker::check_block(u32 module,
                                 ast::BlockIdx block,
                                 const ir::TypeIdx* expected) {
  if (nesting_.exhausted()) {
    report_too_deep(ast.blocks[block].span);
    return error_type();
  }
  const base::NestingScope scope(nesting_);
  const ast::Block& node = ast.blocks[block];
  scopes.emplace_back();
  block_imports_.emplace_back();
  // What the last statement leaves behind: `!` when it diverges
  // (`ret`, `panic`, an if whose arms all return), void otherwise. A
  // block with no value expression falls off the end only when that
  // statement falls through.
  ir::TypeIdx last_stmt = builder.primitive(ir::TypeTag::Void);
  for (ast::StmtIdx stmt : node.statements) {
    last_stmt = check_stmt(module, stmt);
  }
  ir::TypeIdx result = builder.primitive(ir::TypeTag::Void);
  if (node.value.is_valid()) {
    result = check_expr(module, node.value, expected);
    if (expected != nullptr) {
      result = unify(*expected, result, ast.exprs[node.value].span, "block");
    }
    // A `break`, `continue`, or `ret` is a block's value expression in
    // the syntax and leaves the block without a value, so there is none
    // for the engine to carry. Its type is `!`, but an arm's expected
    // type unifies it away, so the syntax is what says it diverges.
    // Control flow that stays inside a loop of the comp block is its own
    // business (docs/spec/comp.md).
    const ast::ExprKind value_kind = ast.exprs[node.value].kind;
    const bool diverges = value_kind == ast::ExprKind::Break ||
                          value_kind == ast::ExprKind::Continue ||
                          value_kind == ast::ExprKind::Return ||
                          is_never(result) || is_void(result);
    if (verify_comp_known && !diverges && !comp_checked_in_scope(node.value) &&
        !comp_known_value(module, node.value, result)) {
      const u32 index = bag.emit<i18n::Key::AnalyzerCompBlockValue>(
          DiagCode::NotCompKnown, ast.exprs[node.value].span);
      (void)index;
    }
  } else {
    // A block with no value expression falls off the end unless its
    // last statement diverges; what else the statement left behind is
    // the statement's business (the unused-value warning), not the
    // block's type.
    result =
        is_never(last_stmt) ? last_stmt : builder.primitive(ir::TypeTag::Void);
    if (expected != nullptr) {
      result = unify(*expected, result, node.span, "block");
    }
  }
  scopes.pop_back();
  block_imports_.pop_back();
  return result;
}

ir::TypeIdx Checker::check_place(u32 module, ast::ExprIdx place) {
  const ast::ExprNode& node = ast.exprs[place];
  switch (node.kind) {
    case ast::ExprKind::Path: {
      const ast::PathIdx path = node.payload.get<ast::ExprPath>().idx;
      PathValue resolved;
      if (!resolve_value_path(module, place, path,
                              node.payload.get<ast::ExprPath>().type_args, {},
                              resolved, analyzer::ReferenceAccess::Write)) {
        return error_type();
      }
      if (resolved.kind != PathValue::Kind::Local) {
        const u32 index = bag.emit<i18n::Key::AnalyzerNotAnAssignablePlace>(
            DiagCode::BadAssignment, node.span);
        (void)index;
        return error_type();
      }
      // Locals shadow everything, but the resolution above may have
      // found the name through another namespace; confirm mutability
      // through the scope entry.
      const Local* local = lookup_local(ast.paths[path].segments.back().name);
      if (local == nullptr || !local->is_mut) {
        const u32 index = bag.emit<i18n::Key::AnalyzerAssignToImmutable>(
            DiagCode::BadAssignment, node.span);
        (void)index;
        return error_type();
      }
      if (verify_comp_known && !local->comp_known) {
        const u32 index = bag.emit<i18n::Key::AnalyzerCompAssignPlace>(
            DiagCode::NotCompKnown, node.span);
        (void)index;
        return error_type();
      }
      return local->type;
    }
    case ast::ExprKind::Field: {
      const ir::TypeIdx receiver =
          check_place(module, node.payload.get<ast::ExprField>().receiver);
      if (is_error(receiver)) {
        return error_type();
      }
      // The field check diagnoses a receiver that is neither a struct
      // nor a tuple; returning early here let the assignment through
      // silently and reached an internal lowering error instead.
      return check_field(module, place, nullptr,
                         analyzer::ReferenceAccess::Write);
    }
    case ast::ExprKind::Index: {
      const ast::ExprIndex& index = node.payload.get<ast::ExprIndex>();
      // A receiver the binding holds as a reference is written through
      // without `mut` on the binding, the way `*r` is: `b[0] = x` for
      // `b: &mut [u8]`. The shared case is refused just below.
      bool ref_receiver = false;
      if (ast.exprs[index.receiver].kind == ast::ExprKind::Path) {
        const ast::PathIdx recv_path =
            ast.exprs[index.receiver].payload.get<ast::ExprPath>().idx;
        const std::span<const ast::Ident> recv_segments =
            ast.paths[recv_path].segments;
        if (recv_segments.size() == 1) {
          const Local* recv_local = lookup_local(recv_segments[0].name);
          if (recv_local != nullptr &&
              (tag_of(recv_local->type) == ir::TypeTag::Ref ||
               tag_of(recv_local->type) == ir::TypeTag::MutRef)) {
            ref_receiver = true;
          }
        }
      }
      const ir::TypeIdx receiver =
          ref_receiver ? check_expr(module, index.receiver, nullptr)
                       : check_place(module, index.receiver);
      if (is_error(receiver)) {
        return error_type();
      }
      // A slice behind a shared reference reads only, exactly like
      // `*r` on a `&T` place: the element is reachable, not writable.
      if (tag_of(receiver) == ir::TypeTag::Ref) {
        const u32 index = bag.emit<i18n::Key::AnalyzerAssignThroughShared>(
            DiagCode::BadAssignment, node.span);
        (void)index;
        return error_type();
      }
      const ir::TypeIdx position = check_expr(module, index.index, nullptr);
      if (is_error(position)) {
        return error_type();
      }
      ir::TypeIdx element = error_type();
      if (range_element(position, element)) {
        const u32 diag = bag.emit<i18n::Key::AnalyzerCannotAssignToRun>(
            DiagCode::BadAssignment, node.span);
        (void)diag;
        return error_type();
      }
      if (!is_error(index_nominal(receiver)) || is_param_value(receiver)) {
        return check_spec_index(module, place, receiver, position, index.index,
                                nullptr, true);
      }
      return check_element_index(receiver, position, index.index, nullptr,
                                 node.span);
    }
    case ast::ExprKind::Deref: {
      // A reference a call answers is a place through its deref, the
      // same as one a local holds: `*v.first_mut().unwrap() = 10`. A
      // reference the binding already holds is a place without `mut` on
      // the binding, which controls reassigning the binding, not the write
      // through the `&mut` it has.
      const ast::ExprIdx deref_inner = node.payload.get<ast::ExprDeref>().inner;
      const ast::ExprKind deref_kind = ast.exprs[deref_inner].kind;
      bool borrow_inner = false;
      if (deref_kind == ast::ExprKind::Path) {
        const ast::PathIdx deref_path =
            ast.exprs[deref_inner].payload.get<ast::ExprPath>().idx;
        const std::span<const ast::Ident> deref_segments =
            ast.paths[deref_path].segments;
        if (deref_segments.size() == 1) {
          const Local* deref_local = lookup_local(deref_segments[0].name);
          if (deref_local != nullptr &&
              (tag_of(deref_local->type) == ir::TypeTag::Ref ||
               tag_of(deref_local->type) == ir::TypeTag::MutRef)) {
            borrow_inner = true;
          }
        }
      }
      const ir::TypeIdx inner =
          (deref_kind == ast::ExprKind::Call ||
           deref_kind == ast::ExprKind::MethodCall || borrow_inner)
              ? check_expr(module, deref_inner, nullptr)
              : check_place(module, deref_inner);
      if (is_error(inner)) {
        return error_type();
      }
      const ir::TypeTag tag = tag_of(inner);
      if (tag == ir::TypeTag::RawMutPtr) {
        require_unsafe(node.span, "Writing through a raw pointer");
        return builder.ref_types()[builder.types()[inner.idx].as_ref()].pointee;
      }
      if (tag != ir::TypeTag::MutRef) {
        const u32 index = bag.emit<i18n::Key::AnalyzerAssignThroughShared>(
            DiagCode::BadAssignment, node.span);
        (void)index;
        return error_type();
      }
      return builder.ref_types()[builder.types()[inner.idx].as_ref()].pointee;
    }
    default: {
      const u32 index = bag.emit<i18n::Key::AnalyzerNotAnAssignablePlace>(
          DiagCode::BadAssignment, node.span);
      (void)index;
      return error_type();
    }
  }
}

ir::TypeIdx Checker::check_stmt(u32 module, ast::StmtIdx stmt) {
  const ast::StmtNode& node = ast.stmts[stmt];
  switch (node.kind) {
    case ast::StmtKind::Decl: {
      const ast::StmtDecl& decl = node.payload.get<ast::StmtDecl>();
      const ir::TypeIdx* expected = nullptr;
      ir::TypeIdx ascribed = error_type();
      if (decl.type.is_valid()) {
        ascribed = resolve_type(module, decl.type, nullptr);
        expected = &ascribed;
      }
      bool entered_comp = false;
      if (decl.is_const) {
        ++comp_depth;
        ++comp_eval_depth;
        entered_comp = true;
      }
      const diag::Span saved_expected_span = expected_span;
      if (expected != nullptr) {
        expected_span = ast.types[decl.type].span;
      }
      const ir::TypeIdx init = check_expr(module, decl.init, expected);
      expected_span = saved_expected_span;
      if (expected != nullptr) {
        unify(*expected, init, ast.exprs[decl.init].span, "declaration",
              ast.types[decl.type].span);
      }
      if ((decl.is_const || verify_comp_known) &&
          !comp_checked_in_scope(decl.init) &&
          (!decl.for_cursor ||
           (ast.exprs[decl.init].kind != ast::ExprKind::Call &&
            ast.exprs[decl.init].kind != ast::ExprKind::MethodCall)) &&
          !comp_known_value(module, decl.init, init)) {
        const diag::Span span = ast.exprs[decl.init].span;
        const u32 index =
            decl.for_cursor
                ? bag.emit<i18n::Key::AnalyzerCompForIterable>(
                      DiagCode::NotCompKnown, span)
                : bag.emit<i18n::Key::AnalyzerConstDeclarationInitializer>(
                      DiagCode::NotCompKnown, span);
        (void)index;
      }
      bind_comp_known = decl.is_const;
      const bool refutable = bind_pattern(module, decl.pattern, init);
      bind_comp_known = false;
      if (entered_comp) {
        --comp_depth;
        --comp_eval_depth;
      }
      if (refutable) {
        const u32 index =
            bag.emit<i18n::Key::AnalyzerRefutablePatternInDeclaration>(
                DiagCode::RefutableLet, ast.patterns[decl.pattern].span);
        (void)index;
      }
      return builder.primitive(ir::TypeTag::Void);
    }
    case ast::StmtKind::Reassign: {
      const ast::StmtReassign& reassign = node.payload.get<ast::StmtReassign>();
      if (comp_eval_depth == 0 &&
          ast.exprs[reassign.place].kind == ast::ExprKind::Path) {
        const ast::PathIdx path =
            ast.exprs[reassign.place].payload.get<ast::ExprPath>().idx;
        const std::span<const ast::Ident> segments = ast.paths[path].segments;
        if (segments.size() == 1) {
          const std::string_view name = segments[0].name;
          // Nothing answers to the name, so the line is almost
          // certainly a declaration that wrote `=` for `:=`
          // ; report that instead of the unresolved value
          // the place check would add.
          if (lookup_local(name) == nullptr && value_param(name) == nullptr &&
              lookup_static(module, name) == nullptr &&
              lookup_function(module, name) == nullptr &&
              !lookup_generic_fn(module, name).is_valid() &&
              find_nominal_in_scope(module, name) == nullptr) {
            const u32 index = bag.emit<i18n::Key::AnalyzerDeclarationSpelling>(
                DiagCode::SpellingSuggestion, node.span, name, name);
            (void)index;
            (void)check_expr(module, reassign.value, nullptr);
            return builder.primitive(ir::TypeTag::Void);
          }
          if (const Local* local = lookup_local(segments[0].name)) {
            // The slot holds the one witness its instantiation fixed,
            // so a second value cannot take the place.
            if (local->own_fn) {
              const u32 index =
                  bag.emit<i18n::Key::AnalyzerOwnFunctionReassign>(
                      DiagCode::BadAssignment, node.span);
              (void)index;
              (void)check_expr(module, reassign.value, nullptr);
              return builder.primitive(ir::TypeTag::Void);
            }
            if (local->comp_known) {
              const u32 index =
                  bag.emit<i18n::Key::AnalyzerConstBindingReassigned>(
                      DiagCode::InvalidComp, node.span);
              (void)index;
              return builder.primitive(ir::TypeTag::Void);
            }
          }
        }
      }
      const ir::TypeIdx place = check_place(module, reassign.place);
      // A failed place is already reported; checking the value against
      // it would silently accept any type through the error slot.
      const ir::TypeIdx value =
          check_expr(module, node.payload.get<ast::StmtReassign>().value,
                     is_error(place) ? nullptr : &place);
      if (is_error(place)) {
        return builder.primitive(ir::TypeTag::Void);
      }
      if (verify_comp_known &&
          !comp_checked_in_scope(node.payload.get<ast::StmtReassign>().value) &&
          !expr_comp_known(module,
                           node.payload.get<ast::StmtReassign>().value)) {
        const u32 index = bag.emit<i18n::Key::AnalyzerCompAssignValue>(
            DiagCode::NotCompKnown,
            ast.exprs[node.payload.get<ast::StmtReassign>().value].span);
        (void)index;
      }
      if (node.payload.get<ast::StmtReassign>().compound) {
        const ir::TypeTag tag = tag_of(place);
        const ast::BinaryOp op = node.payload.get<ast::StmtReassign>().op;
        if (is_float_tag(tag)) {
          // A float answers the four rational operators and nothing
          // else, the same admission the binary form makes.
          if (op == ast::BinaryOp::Pow) {
            const u32 index = bag.emit<i18n::Key::AnalyzerPowerTypeUnsupported>(
                DiagCode::InvalidOperation, node.span);
            (void)index;
            return builder.primitive(ir::TypeTag::Void);
          }
          if (op != ast::BinaryOp::Add && op != ast::BinaryOp::Sub &&
              op != ast::BinaryOp::Mul && op != ast::BinaryOp::Div) {
            const u32 index = bag.emit<i18n::Key::AnalyzerInvalidBinaryOperand>(
                DiagCode::InvalidOperation, node.span, pretty_tag(tag));
            (void)index;
            return builder.primitive(ir::TypeTag::Void);
          }
        } else if (!is_integer_tag(tag)) {
          // A nominal place reaches the operator spec the way the
          // binary form does; the call is recorded on the place for
          // lowering to find.
          const ArithmeticNames names = arithmetic_names(op);
          if (!operator_dispatch_tag(tag) || names.params == 0) {
            const u32 index =
                bag.emit<i18n::Key::AnalyzerCompoundAssignNeedsNumeric>(
                    DiagCode::InvalidOperation, node.span);
            (void)index;
            return builder.primitive(ir::TypeTag::Void);
          }
          if (is_error(check_spec_arithmetic(module, reassign.place, place,
                                             names.spec, names.method,
                                             names.params, nullptr))) {
            return builder.primitive(ir::TypeTag::Void);
          }
        }
      }
      unify(place, value,
            ast.exprs[node.payload.get<ast::StmtReassign>().value].span,
            "assignment");
      return builder.primitive(ir::TypeTag::Void);
    }
    case ast::StmtKind::Expr: {
      const ir::TypeIdx type =
          check_expr(module, node.payload.get<ast::StmtExpr>().value, nullptr);
      if (is_void(type) || is_error(type) || is_never(type)) {
        return type;
      }
      const u32 index = bag.emit<i18n::Key::AnalyzerUnusedValue>(
          DiagCode::MustUse,
          ast.exprs[node.payload.get<ast::StmtExpr>().value].span);
      (void)index;
      return type;
    }
    case ast::StmtKind::Use: {
      // A use binds names; it has no value and never diverges.
      check_use_stmt(module, stmt, node);
      return builder.primitive(ir::TypeTag::Void);
    }
  }
}

}  // namespace analyzer
