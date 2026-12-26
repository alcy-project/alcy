// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <span>
#include <string>
#include <string_view>

#include "ast/ast.h"
#include "diag/builder.h"
#include "diag/origin.h"
#include "diag/span.h"
#include "i18n/messages.h"
#include "linter/context.h"
#include "linter/diag_code.h"
#include "linter/level.h"
#include "linter/rule.h"

// One rule is a type: the identity lint.toml addresses as static
// members, the check as a static run. The concept in rule.h holds each
// to the shape, the registry folds the type list into the runtime
// table, and a rule's definition sits in the group translation unit
// beside the checks it drives.
namespace linter::rules {

// Whether moving an expression out of the construct that wraps it
// cannot change how its neighbours group it. A literal, a place, or a
// call binds tighter than every operator around it; a binary, an if, a
// match, or a closure does not, so those keep the wrapping operator and
// the finding is reported without a repair.
bool binds_tightly(ast::ExprKind kind);

// One finding a rule collected for a group: the span the snippet marks
// and the name the header lists.
struct GroupMember {
  diag::Span span;
  std::string_view name;
};

// Reports findings a rule collected as one diagnostic: the header ends
// with the member names, the snippet marks every span with the label,
// and the first member's span is the primary one. Rules that repair
// the group attach their suggestion to the returned index; a rule with
// a per-finding help attaches it beside the primary span itself.
template <i18n::Key GroupKey, i18n::Key LabelKey, typename... HeaderArgs>
u32 report_group(LintContext& ctx,
                 std::span<const GroupMember> members,
                 HeaderArgs&&... header_args) {
  std::string joined;
  for (const GroupMember& member : members) {
    if (!joined.empty()) {
      joined += ", ";
    }
    joined += member.name;
  }
  const u32 finding = ctx.report<GroupKey>(
      members.front().span, std::forward<HeaderArgs>(header_args)..., joined);
  (void)ctx.bag.label_primary(finding, i18n::text<LabelKey>(ctx.language));
  for (usize i = 1; i < members.size(); ++i) {
    (void)ctx.bag.relate(finding, [&](diag::DiagnosticBuilder& builder) {
      builder.related(members[i].span, i18n::text<LabelKey>(ctx.language),
                      diag::AnnotationRole::Peer);
    });
  }
  return finding;
}

// Rules over the binding analysis: a name and what its scope does with it.
struct UnusedVariable {
  static constexpr std::string_view ID = "unused-variable";
  static constexpr LintLevel DEFAULT_LEVEL = LintLevel::Warn;
  static constexpr LintCode CODE = LintCode::UnusedVariable;
  static constexpr std::string_view SUMMARY = "a binding no expression reads";
  static constexpr bool READS_BINDINGS = true;
  static void run(LintContext& ctx);
};

struct UnusedMut {
  static constexpr std::string_view ID = "unused-mut";
  static constexpr LintLevel DEFAULT_LEVEL = LintLevel::Warn;
  static constexpr LintCode CODE = LintCode::UnusedMut;
  static constexpr std::string_view SUMMARY =
      "a mut binding that is never written";
  static constexpr bool READS_BINDINGS = true;
  static void run(LintContext& ctx);
};

struct Shadow {
  static constexpr std::string_view ID = "shadow";
  static constexpr LintLevel DEFAULT_LEVEL = LintLevel::Allow;
  static constexpr LintCode CODE = LintCode::Shadow;
  static constexpr std::string_view SUMMARY =
      "a binding that shadows one in an enclosing scope";
  static constexpr bool READS_BINDINGS = true;
  static void run(LintContext& ctx);
};

// Rules over control flow: blocks, loops, and returns. Unreachable code
// is opt-in: the lowering pass already warns about the same expression
// (WD003), and the lint exists for a caller that lints without lowering.
struct UnreachableCode {
  static constexpr std::string_view ID = "unreachable-code";
  static constexpr LintLevel DEFAULT_LEVEL = LintLevel::Allow;
  static constexpr LintCode CODE = LintCode::UnreachableCode;
  static constexpr std::string_view SUMMARY =
      "a statement after control leaves the block";
  static void check_block(LintContext& ctx, ast::BlockIdx block);
};

struct WhileTrue {
  static constexpr std::string_view ID = "while-true";
  static constexpr LintLevel DEFAULT_LEVEL = LintLevel::Warn;
  static constexpr LintCode CODE = LintCode::WhileTrue;
  static constexpr std::string_view SUMMARY = "a while over the literal true";
  static constexpr u64 EXPR_KINDS = expr_kinds<ast::ExprKind::While>();
  static void check_expr(LintContext& ctx, ast::ExprIdx expr);
};

struct EmptyLoop {
  static constexpr std::string_view ID = "empty-loop";
  static constexpr LintLevel DEFAULT_LEVEL = LintLevel::Warn;
  static constexpr LintCode CODE = LintCode::EmptyLoop;
  static constexpr std::string_view SUMMARY = "a loop whose body is empty";
  static constexpr u64 EXPR_KINDS = expr_kinds<ast::ExprKind::Loop>();
  static void check_expr(LintContext& ctx, ast::ExprIdx expr);
};

// Rules over expressions.
struct DoubleNegation {
  static constexpr std::string_view ID = "double-negation";
  static constexpr LintLevel DEFAULT_LEVEL = LintLevel::Warn;
  static constexpr LintCode CODE = LintCode::DoubleNegation;
  static constexpr std::string_view SUMMARY = "an operator applied to itself";
  static constexpr u64 EXPR_KINDS = expr_kinds<ast::ExprKind::Unary>();
  static void check_expr(LintContext& ctx, ast::ExprIdx expr);
};

struct SelfComparison {
  static constexpr std::string_view ID = "self-comparison";
  static constexpr LintLevel DEFAULT_LEVEL = LintLevel::Warn;
  static constexpr LintCode CODE = LintCode::SelfComparison;
  static constexpr std::string_view SUMMARY =
      "a comparison whose operands are the same expression";
  static constexpr u64 EXPR_KINDS = expr_kinds<ast::ExprKind::Binary>();
  static void check_expr(LintContext& ctx, ast::ExprIdx expr);
};

struct NestedIf {
  static constexpr std::string_view ID = "nested-if";
  static constexpr LintLevel DEFAULT_LEVEL = LintLevel::Warn;
  static constexpr LintCode CODE = LintCode::NestedIf;
  static constexpr std::string_view SUMMARY =
      "an if whose only statement is another if";
  static constexpr u64 EXPR_KINDS = expr_kinds<ast::ExprKind::If>();
  static void check_expr(LintContext& ctx, ast::ExprIdx expr);
};

// Rules over the checked types: the analyzer's answer for an
// expression rather than the spelling the source wrote.
struct UselessCast {
  static constexpr std::string_view ID = "useless-cast";
  static constexpr LintLevel DEFAULT_LEVEL = LintLevel::Warn;
  static constexpr LintCode CODE = LintCode::UselessCast;
  static constexpr std::string_view SUMMARY =
      "a cast to the type the value already has";
  static constexpr u64 EXPR_KINDS = expr_kinds<ast::ExprKind::Cast>();
  static void check_expr(LintContext& ctx, ast::ExprIdx expr);
};

struct FloatEquality {
  static constexpr std::string_view ID = "float-equality";
  static constexpr LintLevel DEFAULT_LEVEL = LintLevel::Allow;
  static constexpr LintCode CODE = LintCode::FloatEquality;
  static constexpr std::string_view SUMMARY =
      "an equality test on floating-point values";
  static constexpr u64 EXPR_KINDS = expr_kinds<ast::ExprKind::Binary>();
  static void check_expr(LintContext& ctx, ast::ExprIdx expr);
};

struct NeedlessBorrow {
  static constexpr std::string_view ID = "needless-borrow";
  static constexpr LintLevel DEFAULT_LEVEL = LintLevel::Warn;
  static constexpr LintCode CODE = LintCode::NeedlessBorrow;
  static constexpr std::string_view SUMMARY =
      "a borrow of a dereference that is the reference itself";
  static constexpr u64 EXPR_KINDS = expr_kinds<ast::ExprKind::Borrow>();
  static void check_expr(LintContext& ctx, ast::ExprIdx expr);
};

struct LossyCast {
  static constexpr std::string_view ID = "lossy-cast";
  static constexpr LintLevel DEFAULT_LEVEL = LintLevel::Allow;
  static constexpr LintCode CODE = LintCode::LossyCast;
  static constexpr std::string_view SUMMARY =
      "a cast that narrows the value's scalar type";
  static constexpr u64 EXPR_KINDS = expr_kinds<ast::ExprKind::Cast>();
  static void check_expr(LintContext& ctx, ast::ExprIdx expr);
};

struct BoolComparison {
  static constexpr std::string_view ID = "bool-comparison";
  static constexpr LintLevel DEFAULT_LEVEL = LintLevel::Warn;
  static constexpr LintCode CODE = LintCode::BoolComparison;
  static constexpr std::string_view SUMMARY =
      "a comparison of a bool with a literal";
  static constexpr u64 EXPR_KINDS = expr_kinds<ast::ExprKind::Binary>();
  static void check_expr(LintContext& ctx, ast::ExprIdx expr);
};

struct NegativeToUnsigned {
  static constexpr std::string_view ID = "negative-to-unsigned";
  static constexpr LintLevel DEFAULT_LEVEL = LintLevel::Warn;
  static constexpr LintCode CODE = LintCode::NegativeToUnsigned;
  static constexpr std::string_view SUMMARY =
      "a negative literal cast to an unsigned type";
  static constexpr u64 EXPR_KINDS = expr_kinds<ast::ExprKind::Cast>();
  static void check_expr(LintContext& ctx, ast::ExprIdx expr);
};

// Rules over item declarations.
struct MissingDocs {
  static constexpr std::string_view ID = "missing-docs";
  static constexpr LintLevel DEFAULT_LEVEL = LintLevel::Allow;
  static constexpr LintCode CODE = LintCode::MissingDocs;
  static constexpr std::string_view SUMMARY =
      "a public item without a doc comment";
  static void check_item(LintContext& ctx, ast::ItemIdx item);
};

struct TooManyArguments {
  static constexpr std::string_view ID = "too-many-arguments";
  static constexpr LintLevel DEFAULT_LEVEL = LintLevel::Warn;
  static constexpr LintCode CODE = LintCode::TooManyArguments;
  static constexpr std::string_view SUMMARY =
      "a function taking more parameters than the limit";
  static void check_item(LintContext& ctx, ast::ItemIdx item);
};

// A module rule: reachability from the entry point over the checker's
// recorded call graph. A function no call reaches, that is not pub, not
// a spec implementation, and not the entry point, is reported.
struct DeadCode {
  static constexpr std::string_view ID = "dead-code";
  static constexpr LintLevel DEFAULT_LEVEL = LintLevel::Allow;
  static constexpr LintCode CODE = LintCode::DeadCode;
  static constexpr std::string_view SUMMARY = "a function no call reaches";
  static void run(LintContext& ctx);
};

// A module rule: it reads the name-usage table the engine records during
// its walk and reports the imports no path names, and the binding table
// the same walk builds, which carries the block-scoped uses.
struct UnusedImport {
  static constexpr std::string_view ID = "unused-import";
  static constexpr LintLevel DEFAULT_LEVEL = LintLevel::Warn;
  static constexpr LintCode CODE = LintCode::UnusedImport;
  static constexpr std::string_view SUMMARY =
      "an import the module never names";
  static constexpr bool READS_USAGE = true;
  static constexpr bool READS_BINDINGS = true;
  static void run(LintContext& ctx);
};

// A module rule: an import that names exactly what the prelude put in
// scope is the same import twice, and removing it changes nothing. An
// import no path names is unused-import's finding, not this one's.
struct RedundantImport {
  static constexpr std::string_view ID = "redundant-import";
  static constexpr LintLevel DEFAULT_LEVEL = LintLevel::Warn;
  static constexpr LintCode CODE = LintCode::RedundantImport;
  static constexpr std::string_view SUMMARY =
      "an import the prelude already provides";
  static constexpr bool READS_USAGE = true;
  static void run(LintContext& ctx);
};

// A module rule: field reads recorded during the walk. A struct field
// no expression reads - the constructor's own initializer does not
// count - is reported.
struct UnusedField {
  static constexpr std::string_view ID = "unused-field";
  static constexpr LintLevel DEFAULT_LEVEL = LintLevel::Allow;
  static constexpr LintCode CODE = LintCode::UnusedField;
  static constexpr std::string_view SUMMARY =
      "a struct field no expression reads";
  static constexpr bool READS_FIELD_USAGE = true;
  static void run(LintContext& ctx);
};

// A module rule: the package's variant-usage table. A variant of a
// private enum that no value path in the package constructs is
// reported; a pub enum is the package's surface.
struct UnusedVariant {
  static constexpr std::string_view ID = "unused-variant";
  static constexpr LintLevel DEFAULT_LEVEL = LintLevel::Allow;
  static constexpr LintCode CODE = LintCode::UnusedVariant;
  static constexpr std::string_view SUMMARY =
      "an enum variant nothing constructs";
  static constexpr bool READS_VARIANT_USAGE = true;
  static void run(LintContext& ctx);
};

// An expression rule: a match arm the arms above it already cover. An
// arm whose pattern matches anything makes every arm after it
// unreachable; the checker rejects a repeated literal, not this.
struct UnreachablePattern {
  static constexpr std::string_view ID = "unreachable-pattern";
  static constexpr LintLevel DEFAULT_LEVEL = LintLevel::Warn;
  static constexpr LintCode CODE = LintCode::UnreachablePattern;
  static constexpr std::string_view SUMMARY =
      "a match arm an earlier arm already covers";
  static constexpr u64 EXPR_KINDS = expr_kinds<ast::ExprKind::Match>();
  static void check_expr(LintContext& ctx, ast::ExprIdx expr);
};

// A module rule: a scope reads as two sections, the pub surface above
// and the private storage below - a struct's fields, an inherent impl's
// methods, and the module's own declarations each group that way. A
// pub member under a private one is reported against that member, with
// the first private one noted as where the private section starts.
struct MisorderedMembers {
  static constexpr std::string_view ID = "misordered-members";
  static constexpr LintLevel DEFAULT_LEVEL = LintLevel::Allow;
  static constexpr LintCode CODE = LintCode::MisorderedMembers;
  static constexpr std::string_view SUMMARY =
      "a pub member below a private one";
  static void run(LintContext& ctx);
};

// An expression rule: an if whose two branches return the two boolean
// literals, which is the condition itself or its negation.
struct NeedlessBool {
  static constexpr std::string_view ID = "needless-bool";
  static constexpr LintLevel DEFAULT_LEVEL = LintLevel::Warn;
  static constexpr LintCode CODE = LintCode::NeedlessBool;
  static constexpr std::string_view SUMMARY =
      "an if whose branches return true and false";
  static constexpr u64 EXPR_KINDS = expr_kinds<ast::ExprKind::If>();
  static void check_expr(LintContext& ctx, ast::ExprIdx expr);
};

// A module rule: an `#[allow]` entry that silenced nothing in its
// item. The entry is stale once the finding it meant to silence is
// fixed, or the rule is already silent in the configuration.
struct UnusedAllow {
  static constexpr std::string_view ID = "unused-allow";
  static constexpr LintLevel DEFAULT_LEVEL = LintLevel::Warn;
  static constexpr LintCode CODE = LintCode::UnusedAllow;
  static constexpr std::string_view SUMMARY =
      "an allow entry that silences nothing";
  static void run(LintContext& ctx);
};

}  // namespace linter::rules
