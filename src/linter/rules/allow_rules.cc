// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <span>

#include "ast/ast.h"
#include "i18n/messages.h"
#include "linter/context.h"
#include "linter/rule.h"
#include "linter/rules/rules.h"

namespace linter::rules {

namespace {

// Whether one entry silenced nothing. An entry naming no rule was
// already refused by the engine's validation, so it is not reported
// twice.
bool silences_nothing(const LintContext& ctx, const ast::LintAllow& entry) {
  if (find_rule(entry.rule) == nullptr) {
    return false;
  }
  return ctx.allow_used_count(&entry) == 0;
}

}  // namespace

void UnusedAllow::run(LintContext& ctx) {
  for (const ast::ItemIdx item : ctx.module_node().items) {
    const ast::ItemNode& node = ctx.ast.items[item];
    for (const ast::LintAllow& entry : node.lint_allows) {
      if (!silences_nothing(ctx, entry)) {
        continue;
      }
      const LintContext::AllowScope scope = ctx.allow_scope_for_item(item);
      ctx.report<i18n::Key::LintUnusedAllow>(entry.span, entry.rule);
    }
    if (node.kind == ast::ItemKind::Impl) {
      const ast::ItemImpl& impl = node.payload.get<ast::ItemImpl>();
      const auto check_members = [&](std::span<const ast::ItemIdx> members) {
        for (const ast::ItemIdx member : members) {
          for (const ast::LintAllow& entry :
               ctx.ast.items[member].lint_allows) {
            if (!silences_nothing(ctx, entry)) {
              continue;
            }
            const LintContext::AllowScope scope =
                ctx.allow_scope_for_item(member);
            ctx.report<i18n::Key::LintUnusedAllow>(entry.span, entry.rule);
          }
        }
      };
      check_members(impl.methods);
      check_members(impl.consts);
    }
    if (node.kind == ast::ItemKind::Struct) {
      const ast::ItemStruct& declaration = node.payload.get<ast::ItemStruct>();
      for (const ast::ItemStructField& field : declaration.fields) {
        for (const ast::LintAllow& entry : field.lint_allows) {
          if (!silences_nothing(ctx, entry)) {
            continue;
          }
          const LintContext::AllowScope scope = ctx.allow_scope_for_item(item);
          const LintContext::AllowScope field_scope =
              ctx.allow_scope(field.lint_allows);
          ctx.report<i18n::Key::LintUnusedAllow>(entry.span, entry.rule);
        }
      }
    }
  }
}

}  // namespace linter::rules
