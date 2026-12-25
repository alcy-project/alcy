// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <algorithm>
#include <span>
#include <string_view>
#include <vector>

#include "ast/ast.h"
#include "diag/span.h"
#include "fpag/base/numeric.h"
#include "i18n/messages.h"
#include "linter/context.h"
#include "linter/rules/rules.h"
#include "linter/usage.h"

namespace linter::rules {

namespace {

// One enum variant the rule may report: the declaration's name span,
// the variant, and the enum it belongs to.
struct Variant {
  std::string_view name;
  std::string_view enum_name;
  diag::Span span;
  ast::ItemIdx item;
};

}  // namespace

void UnusedVariant::run(LintContext& ctx) {
  if (ctx.variant_usage == nullptr) {
    return;
  }
  // The engine sorted the variant names once before any rule ran.
  const std::span<const std::string_view> used = ctx.variant_usage->names;

  // The variants of the module's private enums. A pub enum is the
  // package's surface: another package may construct every variant, and
  // this run does not read them.
  std::vector<Variant> variants;
  for (const ast::ItemIdx item : ctx.module_node().items) {
    const ast::ItemNode& node = ctx.ast.items[item];
    if (node.kind != ast::ItemKind::Enum || node.is_pub) {
      continue;
    }
    const ast::ItemEnum& declaration = node.payload.get<ast::ItemEnum>();
    for (const ast::ItemEnumVariant& variant : declaration.variants) {
      variants.push_back(Variant{.name = variant.name.name,
                                 .enum_name = declaration.name.name,
                                 .span = variant.name.span,
                                 .item = item});
    }
  }

  // Findings are collected per enum before anything is reported: an
  // enum with several never-constructed variants reads as one
  // diagnostic whose snippet marks every variant.
  std::vector<GroupMember> members;
  std::string_view grouped_enum;
  const auto flush = [&]() {
    if (members.empty()) {
      return;
    }
    if (members.size() == 1) {
      ctx.report<i18n::Key::LintUnusedVariant>(
          members.front().span, members.front().name, grouped_enum);
    } else {
      report_group<i18n::Key::LintUnusedVariantGroup,
                   i18n::Key::LintUnusedVariantLabel>(ctx, members,
                                                      grouped_enum);
    }
    members.clear();
  };
  for (const Variant& variant : variants) {
    if (grouped_enum != variant.enum_name) {
      flush();
      grouped_enum = variant.enum_name;
    }
    if (std::binary_search(used.begin(), used.end(), variant.name)) {
      continue;
    }
    const LintContext::AllowScope scope =
        ctx.allow_scope_for_item(variant.item);
    if (ctx.allows_rule("unused-variant", variant.span)) {
      continue;
    }
    members.push_back(GroupMember{variant.span, variant.name});
  }
  flush();
}

}  // namespace linter::rules
