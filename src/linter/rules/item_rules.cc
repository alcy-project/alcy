// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "ast/ast.h"
#include "fpag/base/numeric.h"
#include "i18n/messages.h"
#include "linter/context.h"
#include "linter/rules/rules.h"

namespace linter::rules {

namespace {

// The parameter count above which a declaration is hard to call. Every
// rule can be given this in lint.toml through too-many-arguments;
// seven is the default the option falls back to.
constexpr u32 DEFAULT_MAX_ARGS = 7;

// Whether a kind is a declaration a reader calls by name and can
// therefore expect a doc comment on. An impl block is addressed through
// its methods; a use names something else's declaration; a compiler
// intrinsic has no source to document.
bool documented_kind(ast::ItemKind kind) {
  using K = ast::ItemKind;
  switch (kind) {
    case K::Fn:
    case K::Struct:
    case K::Enum:
    case K::Spec:
    case K::Static:
    case K::Const: return true;
    default: return false;
  }
}

void check_missing_docs(LintContext& ctx, ast::ItemIdx item) {
  const ast::ItemNode& node = ctx.ast.items[item];
  if (!node.is_pub || !node.docs.empty() || !documented_kind(node.kind)) {
    return;
  }
  ctx.report<i18n::Key::LintMissingDocs>(node.span, node.name());
}

void check_too_many_arguments(LintContext& ctx, ast::ItemIdx item) {
  const ast::ItemNode& node = ctx.ast.items[item];
  if (node.kind != ast::ItemKind::Fn) {
    return;
  }
  const ast::ItemFn& fn = node.payload.get<ast::ItemFn>();
  u32 count = 0;
  for (const ast::ItemFnParam& param : fn.params) {
    if (!param.is_variadic) {
      ++count;
    }
  }
  const u32 configured = ctx.setting().max_args;
  const u32 limit = configured == 0 ? DEFAULT_MAX_ARGS : configured;
  if (count > limit) {
    ctx.report<i18n::Key::LintTooManyArguments>(fn.name.span, fn.name.name,
                                                count, limit);
  }
}

// The span of the declaration's name, which is where a section finding
// points: the whole item's span would render a body as a snippet.
diag::Span member_name_span(const ast::ItemNode& node) {
  using K = ast::ItemKind;
  switch (node.kind) {
    case K::Fn: return node.payload.get<ast::ItemFn>().name.span;
    case K::Struct: return node.payload.get<ast::ItemStruct>().name.span;
    case K::Enum: return node.payload.get<ast::ItemEnum>().name.span;
    case K::Spec: return node.payload.get<ast::ItemSpec>().name.span;
    case K::Static: return node.payload.get<ast::ItemStatic>().name.span;
    case K::Const: return node.payload.get<ast::ItemConst>().name.span;
    default: return node.span;
  }
}

// A struct's fields read as two sections: the pub surface above, the
// private storage below. A pub field under a private one is reported
// against that field, with the first private field as the note. The
// struct's own pub changes nothing: a pub struct's private fields are
// still its private section.
void check_field_order(LintContext& ctx, const ast::ItemNode& node) {
  const ast::ItemStruct& declaration = node.payload.get<ast::ItemStruct>();
  bool seen_private = false;
  diag::Span first_private;
  for (const ast::ItemStructField& field : declaration.fields) {
    if (!field.is_pub) {
      if (!seen_private) {
        seen_private = true;
        first_private = field.name.span;
      }
      continue;
    }
    if (seen_private) {
      const LintContext::AllowScope scope =
          ctx.allow_scope_for_span(field.name.span);
      const u32 finding = ctx.report<i18n::Key::LintMisorderedFields>(
          field.name.span, field.name.name, declaration.name.name);
      ctx.label<i18n::Key::LintMisorderedNote>(finding, first_private);
    }
  }
}

// An inherent impl's methods group the same way: the pub API above, the
// private helpers below. A spec impl is skipped - which methods it
// names is the spec's decision, not the impl's ordering.
void check_method_order(LintContext& ctx, const ast::ItemNode& node) {
  const ast::ItemImpl& impl = node.payload.get<ast::ItemImpl>();
  if (impl.spec.is_valid()) {
    return;
  }
  bool seen_private = false;
  diag::Span first_private;
  for (const ast::ItemIdx method : impl.methods) {
    const ast::ItemNode& method_node = ctx.ast.items[method];
    if (!method_node.is_pub) {
      if (!seen_private) {
        seen_private = true;
        first_private = member_name_span(method_node);
      }
      continue;
    }
    if (seen_private) {
      const LintContext::AllowScope scope =
          ctx.allow_scope_for_span(member_name_span(method_node));
      const u32 finding = ctx.report<i18n::Key::LintMisorderedMembers>(
          member_name_span(method_node), method_node.name());
      ctx.label<i18n::Key::LintMisorderedNote>(finding, first_private);
    }
  }
}

}  // namespace

void MissingDocs::check_item(LintContext& ctx, ast::ItemIdx item) {
  check_missing_docs(ctx, item);
}

void TooManyArguments::check_item(LintContext& ctx, ast::ItemIdx item) {
  check_too_many_arguments(ctx, item);
}

// The module's own declarations read as two sections as well: the pub
// API above, the private helpers and storage below. Imports, impl
// blocks, and extern blocks carry no pub section of their own - an
// impl's pub-ness lives in its methods, which are ordered above - so
// they neither open nor close the private section. Every other named
// declaration joins it.
void MisorderedMembers::run(LintContext& ctx) {
  bool seen_private = false;
  diag::Span first_private;
  for (const ast::ItemIdx item : ctx.module_node().items) {
    const ast::ItemNode& node = ctx.ast.items[item];
    // Nested sections first: a struct and an inherent impl group the
    // way their container does.
    if (node.kind == ast::ItemKind::Struct) {
      check_field_order(ctx, node);
    } else if (node.kind == ast::ItemKind::Impl) {
      check_method_order(ctx, node);
    }
    using K = ast::ItemKind;
    const bool ordered = node.kind == K::Fn || node.kind == K::Struct ||
                         node.kind == K::Enum || node.kind == K::Spec ||
                         node.kind == K::Static || node.kind == K::Const;
    if (!ordered) {
      continue;
    }
    if (!node.is_pub) {
      if (!seen_private) {
        seen_private = true;
        first_private = member_name_span(node);
      }
      continue;
    }
    if (seen_private) {
      const LintContext::AllowScope scope =
          ctx.allow_scope_for_span(member_name_span(node));
      const u32 finding = ctx.report<i18n::Key::LintMisorderedMembers>(
          member_name_span(node), node.name());
      ctx.label<i18n::Key::LintMisorderedNote>(finding, first_private);
    }
  }
}

}  // namespace linter::rules
