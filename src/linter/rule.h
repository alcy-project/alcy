// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <array>
#include <concepts>
#include <span>
#include <string_view>

#include "ast/ast.h"
#include "fpag/base/numeric.h"
#include "linter/diag_code.h"
#include "linter/level.h"

namespace linter {

struct LintContext;

// The ids every registered rule answers to, in registry order. The
// pool a did-you-mean suggestion reads, so the pool cannot drift from
// the registry.
std::span<const std::string_view> rule_ids();

// A rule that reads the module's binding table declares the fact, so the
// engine builds the table once and the three rules over a name share it.
// A rule without the member does not read the table.
template <typename R>
concept ReadsBindings = requires {
  { R::READS_BINDINGS } -> std::convertible_to<bool>;
} && R::READS_BINDINGS;

// A rule that reads the module's name-usage table declares the fact, so
// the engine records the paths during the one walk instead of letting
// the rule walk the syntax again. A rule without the member does not
// read it.
template <typename R>
concept ReadsUsage = requires {
  { R::READS_USAGE } -> std::convertible_to<bool>;
} && R::READS_USAGE;

// A rule that reads the module's field-usage table declares the fact.
template <typename R>
concept ReadsFieldUsage = requires {
  { R::READS_FIELD_USAGE } -> std::convertible_to<bool>;
} && R::READS_FIELD_USAGE;

// A rule that reads the package's variant-usage table declares the
// fact.
template <typename R>
concept ReadsVariantUsage = requires {
  { R::READS_VARIANT_USAGE } -> std::convertible_to<bool>;
} && R::READS_VARIANT_USAGE;

// The identity every rule carries.
template <typename R>
concept RuleIdentity = requires {
  { R::ID } -> std::convertible_to<std::string_view>;
  { R::DEFAULT_LEVEL } -> std::convertible_to<LintLevel>;
  { R::CODE } -> std::convertible_to<LintCode>;
  { R::SUMMARY } -> std::convertible_to<std::string_view>;
};

// A rule states one check shape. A module rule runs itself and walks
// what it needs; an expression or item rule is a hook the engine's
// single shared traversal dispatches to, so rules over the same node
// family do not each walk the syntax.
template <typename R>
concept ModuleRule = requires(LintContext& ctx) { R::run(ctx); };

// An expression rule states the kinds its check reads, as the mask
// the engine dispatches by, so the walk reads a node's kind once and
// visits the rules that named it.
template <typename R>
concept ExprRule = requires(LintContext& ctx, ast::ExprIdx expr) {
  R::check_expr(ctx, expr);
} && requires {
  { R::EXPR_KINDS } -> std::convertible_to<u64>;
};

template <typename R>
concept ItemRule =
    requires(LintContext& ctx, ast::ItemIdx item) { R::check_item(ctx, item); };

template <typename R>
concept BlockRule = requires(LintContext& ctx, ast::BlockIdx block) {
  R::check_block(ctx, block);
};

// One check the linter runs, as a type: the identity lint.toml
// addresses and the check itself live in one place, and this concept
// holds every rule to the shape, so a rule that forgets a field or
// misspells one fails here instead of at the registry.
template <typename R>
concept RuleType = RuleIdentity<R> && (ModuleRule<R> || ExprRule<R> ||
                                       ItemRule<R> || BlockRule<R>);

// One bit per expression kind, and the mask a rule builds from the
// kinds it names.
constexpr u64 expr_kind_bit(ast::ExprKind kind) {
  return u64{1} << static_cast<u32>(kind);
}

template <ast::ExprKind... KINDS>
constexpr u64 expr_kinds() {
  return (expr_kind_bit(KINDS) | ...);
}

// The row the runtime reads. A rule type compiles to one of these in
// the registry's table: the engine iterates rows and lint.toml's rule
// names resolve against them, so the dispatch is one function pointer
// per rule whatever the type carries.
struct Rule {
  std::string_view id;
  LintLevel default_level;
  LintCode code;
  // One line describing what the rule reports, for --help and the
  // module's README. Not the message a finding carries.
  std::string_view summary;
  // Exactly one of the check shapes is set; the concept and the static
  // assertion in rule_row hold that.
  void (*run)(LintContext&);
  void (*check_expr)(LintContext&, ast::ExprIdx);
  void (*check_item)(LintContext&, ast::ItemIdx);
  void (*check_block)(LintContext&, ast::BlockIdx);
  // The kinds check_expr reads, one bit per kind; zero for a rule over
  // another node family.
  u64 expr_kinds = 0;
  // Whether the rule reads the binding table the engine builds once per
  // module, rather than walking the syntax itself.
  bool reads_bindings = false;
  // Whether the rule reads the name-usage table the engine records
  // during the same walk.
  bool reads_usage = false;
  // Whether the rule reads the field-usage table.
  bool reads_field_usage = false;
  // Whether the rule reads the package's variant-usage table.
  bool reads_variant_usage = false;
};

template <RuleType R>
constexpr Rule rule_row() {
  static_assert((ModuleRule<R> ? 1 : 0) + (ExprRule<R> ? 1 : 0) +
                        (ItemRule<R> ? 1 : 0) + (BlockRule<R> ? 1 : 0) ==
                    1,
                "a rule states exactly one check shape");
  Rule rule{};
  rule.id = R::ID;
  rule.default_level = R::DEFAULT_LEVEL;
  rule.code = R::CODE;
  rule.summary = R::SUMMARY;
  if constexpr (ModuleRule<R>) {
    rule.run = &R::run;
  }
  if constexpr (ExprRule<R>) {
    static_assert(R::EXPR_KINDS != 0, "an expression rule names a kind");
    rule.check_expr = &R::check_expr;
    rule.expr_kinds = R::EXPR_KINDS;
  }
  if constexpr (ItemRule<R>) {
    rule.check_item = &R::check_item;
  }
  if constexpr (BlockRule<R>) {
    rule.check_block = &R::check_block;
  }
  rule.reads_bindings = ReadsBindings<R>;
  rule.reads_usage = ReadsUsage<R>;
  rule.reads_field_usage = ReadsFieldUsage<R>;
  rule.reads_variant_usage = ReadsVariantUsage<R>;
  return rule;
}

// Folds a list of rule types into the runtime table. The list's order
// is the table's order, which is the index the parsed configuration is
// aligned with, so a rule is appended and never inserted.
template <RuleType... Rs>
constexpr std::array<Rule, sizeof...(Rs)> rule_table() {
  return {{rule_row<Rs>()...}};
}

// Every rule, in registration order.
std::span<const Rule> all_rules();

// The registry index of a rule, or one past the end for a name no rule
// uses.
constexpr u32 NO_RULE = ~u32{0};

u32 rule_index(std::string_view id);

// The rule a name selects, or nullptr.
const Rule* find_rule(std::string_view id);

}  // namespace linter
