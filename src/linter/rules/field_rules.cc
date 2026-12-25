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

// One struct field the rule may report: the declaration's name span,
// the struct it belongs to, and the field's own allow entries.
struct Field {
  std::string_view name;
  std::string_view struct_name;
  diag::Span span;
  ast::ItemIdx item;
  std::span<const ast::LintAllow> allows;
};

}  // namespace

void UnusedField::run(LintContext& ctx) {
  if (ctx.field_usage == nullptr) {
    return;
  }
  // The engine sorted the field names once before any rule ran.
  const std::span<const std::string_view> read = ctx.field_usage->names;

  // The struct fields the module declares. A pub field is the package's
  // surface; the struct's own pub does not make every field one.
  std::vector<Field> fields;
  for (const ast::ItemIdx item : ctx.module_node().items) {
    const ast::ItemNode& node = ctx.ast.items[item];
    if (node.kind != ast::ItemKind::Struct) {
      continue;
    }
    // A pub field is the package's surface even on a private struct (a
    // nested module may read it); the struct's own pub does not make
    // every field one.
    const ast::ItemStruct& declaration = node.payload.get<ast::ItemStruct>();
    for (const ast::ItemStructField& field : declaration.fields) {
      if (field.is_pub) {
        continue;
      }
      fields.push_back(Field{.name = field.name.name,
                             .struct_name = declaration.name.name,
                             .span = field.name.span,
                             .item = item,
                             .allows = field.lint_allows});
    }
  }

  // Findings are collected per struct before anything is reported: a
  // struct with several never-read fields reads as one diagnostic
  // whose snippet marks every field, not as one diagnostic per field
  // repeating the struct's name.
  std::vector<GroupMember> members;
  std::string_view grouped_struct;
  const auto flush = [&]() {
    if (members.empty()) {
      return;
    }
    if (members.size() == 1) {
      ctx.report<i18n::Key::LintUnusedField>(
          members.front().span, members.front().name, grouped_struct);
    } else {
      report_group<i18n::Key::LintUnusedFieldGroup,
                   i18n::Key::LintUnusedFieldLabel>(ctx, members,
                                                    grouped_struct);
    }
    members.clear();
  };
  for (const Field& field : fields) {
    if (grouped_struct != field.struct_name) {
      flush();
      grouped_struct = field.struct_name;
    }
    if (std::binary_search(read.begin(), read.end(), field.name)) {
      continue;
    }
    const LintContext::AllowScope scope = ctx.allow_scope_for_item(field.item);
    const LintContext::AllowScope field_scope = ctx.allow_scope(field.allows);
    if (ctx.allows_rule("unused-field", field.span)) {
      continue;
    }
    members.push_back(GroupMember{field.span, field.name});
  }
  flush();
}

}  // namespace linter::rules
