// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "linter/engine.h"

#include <algorithm>
#include <array>
#include <span>
#include <string_view>
#include <vector>

#include "analyzer/resolve.h"
#include "analyzer/types.h"
#include "ast/ast.h"
#include "diag/bag.h"
#include "diag/span.h"
#include "diag/suggest.h"
#include "fpag/base/numeric.h"
#include "fpag/debug/profiler/profile_scope.h"
#include "i18n/messages.h"
#include "linter/bindings.h"
#include "linter/config.h"
#include "linter/context.h"
#include "linter/diag_code.h"
#include "linter/level.h"
#include "linter/rule.h"
#include "linter/usage.h"
#include "linter/walk.h"
#include "pipeline/pipeline_context.h"
#include "text/suggest.h"

namespace linter {

namespace {

// A rule's position in the registry, which is the index the settings
// are read by. The active lists hold rows from the same array, so the
// difference is the position.
u32 rule_position(const Rule* rule) {
  return static_cast<u32>(rule - all_rules().data());
}

// The one walk's dispatch: every enabled rule over a node reaches each
// node its kind selects, in registry order, with the context naming it.
void dispatch_expr(LintContext& ctx, ast::ExprIdx expr) {
  const u32 kind = static_cast<u32>(ctx.ast.exprs[expr].kind);
  for (const ActiveRule& active : ctx.active_expr[kind]) {
    ctx.rule = active.rule;
    ctx.rule_index_value = active.index;
    active.rule->check_expr(ctx, expr);
  }
}

void dispatch_item(LintContext& ctx, ast::ItemIdx item) {
  for (const ActiveRule& active : ctx.active_item) {
    ctx.rule = active.rule;
    ctx.rule_index_value = active.index;
    active.rule->check_item(ctx, item);
  }
}

void dispatch_block(LintContext& ctx, ast::BlockIdx block) {
  for (const ActiveRule& active : ctx.active_block) {
    ctx.rule = active.rule;
    ctx.rule_index_value = active.index;
    active.rule->check_block(ctx, block);
  }
}

// The usage table rides the same walk: a rule that reads it asks for it
// once, and every path the walk reaches contributes its head.
void collect_path(LintContext& ctx, ast::PathIdx path) {
  if (ctx.usage_index == nullptr) {
    return;
  }
  const ast::Path& node = ctx.ast.paths[path];
  if (!node.segments.empty()) {
    ctx.usage_index->names.push_back(node.segments[0].name);
  }
}

// The field-usage table rides the same walk as the path heads.
void collect_field_read(LintContext& ctx, std::string_view name) {
  if (ctx.field_usage != nullptr) {
    ctx.field_usage->names.push_back(name);
  }
}

// The variant-usage table rides the same walk, and accumulates across
// modules: a variant the declaring module never names may be another
// module's constructor.
void collect_variant_read(LintContext& ctx, std::string_view name) {
  if (ctx.variant_usage != nullptr) {
    ctx.variant_usage->names.push_back(name);
  }
}

// An allow entry naming no rule is refused here, before any rule
// runs: the parser stores rule ids unresolved because the registry
// is the linter's, so this is where the closed set catches up. The
// diagnostic is an error whatever the levels say, like an unknown
// rule in lint.toml.
void validate_allows(LintContext& ctx) {
  const auto check = [&](std::span<const ast::LintAllow> entries) {
    for (const ast::LintAllow& entry : entries) {
      if (find_rule(entry.rule) == nullptr) {
        // The span covers the quoted rule id; the fix rewrites the
        // text between the quotes.
        const diag::Span inner =
            entry.span.length >= 2 ? diag::Span{.file = entry.span.file,
                                                .offset = entry.span.offset + 1,
                                                .length = entry.span.length - 2}
                                   : entry.span;
        const u32 emitted =
            diag::emit_did_you_mean<i18n::Key::LintAllowUnknownRule,
                                    i18n::Key::LintDidYouMean>(
                ctx.bag, LintCode::ConfigSemanticError, entry.span,
                text::best_match(entry.rule, rule_ids()), inner, entry.rule);
        (void)emitted;
      }
    }
  };
  for (const ast::ItemIdx item : ctx.module_node().items) {
    const ast::ItemNode& node = ctx.ast.items[item];
    check(node.lint_allows);
    if (node.kind == ast::ItemKind::Impl) {
      const ast::ItemImpl& impl = node.payload.get<ast::ItemImpl>();
      for (const ast::ItemIdx member : impl.methods) {
        check(ctx.ast.items[member].lint_allows);
      }
      for (const ast::ItemIdx member : impl.consts) {
        check(ctx.ast.items[member].lint_allows);
      }
    }
    if (node.kind == ast::ItemKind::Struct) {
      for (const ast::ItemStructField& field :
           node.payload.get<ast::ItemStruct>().fields) {
        check(field.lint_allows);
      }
    }
  }
}

}  // namespace

bool lintable(const analyzer::ModuleTree& tree, u32 module) {
  // A staged prelude is the toolchain's and a path dependency's modules
  // belong to the package that declares them; lint.toml configures the
  // goal package alone, so neither is checked.
  const analyzer::ModuleNode& node = *tree.modules[module];
  if (node.is_staged) {
    return false;
  }
  return tree.module_root(module) == analyzer::NO_PACKAGE_ROOT;
}

LintStats run_lints(pipeline::PipelineContext& ctx,
                    const analyzer::CheckedPackage& package,
                    const LintConfig& config) {
  const u32 warnings_before = ctx.bag.warning_count();
  const u32 errors_before = ctx.bag.error_count();

  PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(ctx.profiler, "lint", "frontend");
  LintContext lint(package, ctx.ast, ctx.sources, config, ctx.bag,
                   ctx.bag.language());
  const std::span<const Rule> all = all_rules();

  // The rules that read a node are dispatched from one walk; the rest
  // run themselves. The split is built once, because the configuration
  // does not change between modules.
  std::array<std::vector<ActiveRule>, ast::EXPR_KIND_COUNT> expr_rules;
  std::vector<ActiveRule> item_rules;
  std::vector<ActiveRule> block_rules;
  std::vector<const Rule*> run_rules;
  bool needs_bindings = false;
  bool needs_usage = false;
  bool needs_field_usage = false;
  bool needs_variant_usage = false;
  for (u32 index = 0; index < static_cast<u32>(all.size()); ++index) {
    if (config.setting(index).level == LintLevel::Allow) {
      continue;
    }
    const Rule& rule = all[index];
    needs_bindings = needs_bindings || rule.reads_bindings;
    needs_usage = needs_usage || rule.reads_usage;
    needs_field_usage = needs_field_usage || rule.reads_field_usage;
    needs_variant_usage = needs_variant_usage || rule.reads_variant_usage;
    if (rule.check_expr != nullptr) {
      for (u32 kind = 0; kind < ast::EXPR_KIND_COUNT; ++kind) {
        if ((rule.expr_kinds & (u64{1} << kind)) != 0) {
          expr_rules[kind].push_back(ActiveRule{&rule, index});
        }
      }
    } else if (rule.check_item != nullptr) {
      item_rules.push_back(ActiveRule{&rule, index});
    } else if (rule.check_block != nullptr) {
      block_rules.push_back(ActiveRule{&rule, index});
    } else {
      run_rules.push_back(&rule);
    }
  }

  bool any_expr = false;
  for (u32 kind = 0; kind < ast::EXPR_KIND_COUNT; ++kind) {
    any_expr = any_expr || !expr_rules[kind].empty();
    lint.active_expr[kind] = std::span<const ActiveRule>(expr_rules[kind]);
  }
  lint.active_item = std::span<const ActiveRule>(item_rules);
  lint.active_block = std::span<const ActiveRule>(block_rules);

  Visitor visitor;
  if (any_expr) {
    visitor.expr = &dispatch_expr;
  }
  if (!item_rules.empty()) {
    visitor.item = &dispatch_item;
  }
  if (!block_rules.empty()) {
    visitor.block = &dispatch_block;
  }
  const bool walk = visitor.expr != nullptr || visitor.item != nullptr ||
                    visitor.block != nullptr;

  BindingIndex bindings;
  NameUsage usage;
  FieldUsage fields;
  VariantUsage variants;
  for (u32 module = 0; module < package.tree.modules.size(); ++module) {
    if (!lintable(package.tree, module)) {
      continue;
    }
    lint.module = module;
    validate_allows(lint);
    lint.binding_index = nullptr;
    lint.usage_index = nullptr;
    lint.field_usage = nullptr;
    // The variant table is package-wide and never cleared: what one
    // module names stays named for the rules that run after its walk.
    lint.variant_usage = needs_variant_usage ? &variants : nullptr;
    if (needs_bindings) {
      collect_bindings(lint, bindings);
      lint.binding_index = &bindings;
    }
    // The usage table exists to answer unused-import, which can only
    // report a module that writes at least one import. Every other
    // module skips the path callbacks entirely.
    bool usage_here = false;
    if (needs_usage) {
      for (const ast::ItemIdx item : package.tree.modules[module]->items) {
        if (ctx.ast.items[item].kind == ast::ItemKind::Use) {
          usage_here = true;
          break;
        }
      }
      if (usage_here) {
        usage.names.clear();
        usage.sorted = false;
        lint.usage_index = &usage;
      }
    }
    if (needs_field_usage) {
      fields.names.clear();
      fields.sorted = false;
      lint.field_usage = &fields;
    }
    if (walk || usage_here || lint.field_usage != nullptr ||
        lint.variant_usage != nullptr) {
      Visitor module_visitor = visitor;
      if (usage_here) {
        module_visitor.path = &collect_path;
      }
      if (lint.field_usage != nullptr) {
        module_visitor.field_read = &collect_field_read;
      }
      if (lint.variant_usage != nullptr) {
        module_visitor.variant_read = &collect_variant_read;
      }
      walk_module(lint, module_visitor);
    }
    // One sort per table, before any rule reads it: the three unused-*
    // rules used to copy and sort the same names for themselves.
    if (usage_here && !usage.sorted) {
      std::sort(usage.names.begin(), usage.names.end());
      usage.sorted = true;
    }
    if (lint.field_usage != nullptr && !fields.sorted) {
      std::sort(fields.names.begin(), fields.names.end());
      fields.sorted = true;
    }
    if (lint.variant_usage != nullptr && !variants.sorted) {
      std::sort(variants.names.begin(), variants.names.end());
      variants.sorted = true;
    }
    for (const Rule* rule : run_rules) {
      lint.rule = rule;
      lint.rule_index_value = rule_position(rule);
      rule->run(lint);
    }
  }
  return LintStats{
      .warnings = ctx.bag.warning_count() - warnings_before,
      .errors = ctx.bag.error_count() - errors_before,
  };
}

}  // namespace linter
