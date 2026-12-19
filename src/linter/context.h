// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <array>
#include <iterator>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "analyzer/resolve.h"
#include "analyzer/types.h"
#include "ast/ast.h"
#include "diag/bag.h"
#include "diag/diagnostic.h"
#include "diag/span.h"
#include "fpag/base/numeric.h"
#include "i18n/language.h"
#include "i18n/messages.h"
#include "linter/config.h"
#include "linter/level.h"
#include "linter/rule.h"
#include "source/source.h"

namespace linter {

struct BindingIndex;
struct FieldUsage;
struct NameUsage;
struct VariantUsage;

// One entry of a dispatch list: the rule, and its registry index, which
// is the row a finding it reports is attributed to.
struct ActiveRule {
  const Rule* rule = nullptr;
  u32 index = NO_RULE;
};

// What one rule run reads. The context is rebuilt for each module, so a
// rule addresses the module it is checking through this rather than
// through a parameter of its own; the alternative is every rule
// carrying the same argument list.
//
// Nothing here is owned: the package, the syntax arena, the sources,
// and the bag all outlive the run. The context is a view assembled by
// the engine.
struct LintContext {
  const analyzer::CheckedPackage& package;
  ast::AstArena& ast;
  const source::SourceManager& sources;
  const LintConfig& config;
  diag::DiagBag& bag;
  i18n::Language language;

  LintContext(const analyzer::CheckedPackage& checked,
              ast::AstArena& arena,
              const source::SourceManager& manager,
              const LintConfig& settings,
              diag::DiagBag& diagnostics,
              i18n::Language lang)
      : package(checked),
        ast(arena),
        sources(manager),
        config(settings),
        bag(diagnostics),
        language(lang) {}

  // The rule being run, and its index in the registry. Set by the
  // engine before run() is called; a rule reads them rather than
  // naming itself at every report.
  const Rule* rule = nullptr;
  u32 rule_index_value = NO_RULE;
  // The module being checked, and its file. A rule that walks the
  // package loops the modules itself and does not read these.
  u32 module = 0;
  // The module's binding table, built once by the engine when an
  // enabled rule reads it. Null when no enabled rule does, so a rule
  // that asks for it either finds the answer or is not running.
  const BindingIndex* binding_index = nullptr;
  // The head names the module's paths use, recorded by the engine's
  // walk when an enabled rule reads it. Null when no enabled rule does.
  // The engine writes it; a rule only reads it.
  NameUsage* usage_index = nullptr;
  // The field names the module reads, recorded by the same walk. Null
  // when no enabled rule reads it.
  FieldUsage* field_usage = nullptr;
  // The variant names the package names, accumulated by the engine
  // across every module's walk. Written during the walks and read after
  // them; null when no enabled rule reads it.
  VariantUsage* variant_usage = nullptr;
  // The rules the engine's single walk dispatches expressions, items,
  // and blocks to, in registry order. Expressions are split by kind,
  // because a rule states the kinds it reads, so a node reaches only
  // the rules that named its kind. Engine plumbing; a rule does not
  // read these.
  std::array<std::span<const ActiveRule>, ast::EXPR_KIND_COUNT> active_expr;
  std::span<const ActiveRule> active_item;
  std::span<const ActiveRule> active_block;

  // The `#[allow]` entries of the items being walked, outermost
  // first. The walk pushes an item's entries on entry and pops them
  // on exit; a rule that runs after the walk pushes the scope its
  // finding belongs to itself. An entry counts as used once it has
  // silenced a finding, which is what the unused-allow rule reads.
  std::vector<std::span<const ast::LintAllow>> allow_stack;
  std::unordered_map<const ast::LintAllow*, u32> allow_used;

  // Pushes one item's allow entries. Returns the frame count pushed,
  // for the matching pop.
  usize push_allows(std::span<const ast::LintAllow> entries) {
    if (entries.empty()) {
      return 0;
    }
    allow_stack.push_back(entries);
    return 1;
  }

  void pop_allows(usize frames) {
    allow_stack.resize(allow_stack.size() - frames);
  }

  // Pushes the allow entries of every item of the current module
  // whose span contains `span`: the item itself and, for a method,
  // its impl block. Returns the frame count pushed.
  usize push_allows_for_span(diag::Span span) {
    usize frames = 0;
    const auto contains = [](diag::Span outer, diag::Span inner) {
      return outer.file == inner.file && outer.contains(inner);
    };
    for (const ast::ItemIdx item : module_node().items) {
      const ast::ItemNode& node = ast.items[item];
      if (contains(node.span, span)) {
        frames += push_allows(node.lint_allows);
      }
      if (node.kind == ast::ItemKind::Impl) {
        const ast::ItemImpl& impl = node.payload.get<ast::ItemImpl>();
        for (const ast::ItemIdx member : impl.methods) {
          if (contains(ast.items[member].span, span)) {
            frames += push_allows(ast.items[member].lint_allows);
          }
        }
        for (const ast::ItemIdx member : impl.consts) {
          if (contains(ast.items[member].span, span)) {
            frames += push_allows(ast.items[member].lint_allows);
          }
        }
      }
    }
    return frames;
  }

  // Pushes the allow entries of an item and its impl block, for a
  // report that names the item rather than a span inside it.
  usize push_item_chain(ast::ItemIdx item) {
    usize frames = 0;
    for (const ast::ItemIdx top : module_node().items) {
      const ast::ItemNode& node = ast.items[top];
      if (top == item) {
        frames += push_allows(node.lint_allows);
      }
      if (node.kind == ast::ItemKind::Impl) {
        const ast::ItemImpl& impl = node.payload.get<ast::ItemImpl>();
        const auto member = [&](ast::ItemIdx candidate) {
          return candidate == item;
        };
        bool inside = false;
        for (const ast::ItemIdx method : impl.methods) {
          inside = inside || member(method);
        }
        for (const ast::ItemIdx constant : impl.consts) {
          inside = inside || member(constant);
        }
        if (inside) {
          frames += push_allows(node.lint_allows);
          frames += push_allows(ast.items[item].lint_allows);
        }
      }
    }
    return frames;
  }

  // Restores the allow stack a push left behind. The walk and the
  // after-walk rules hold one around the reports they make.
  struct AllowScope {
    LintContext& ctx;
    usize frames;
    AllowScope(LintContext& owner, usize count) : ctx(owner), frames(count) {}
    ~AllowScope() { ctx.pop_allows(frames); }
    AllowScope(const AllowScope&) = delete;
    AllowScope& operator=(const AllowScope&) = delete;
    AllowScope(AllowScope&& other) noexcept
        : ctx(other.ctx), frames(other.frames) {
      other.frames = 0;
    }
    AllowScope& operator=(AllowScope&&) = delete;
  };

  [[nodiscard]] AllowScope allow_scope(
      std::span<const ast::LintAllow> entries) {
    return AllowScope{*this, push_allows(entries)};
  }

  [[nodiscard]] AllowScope allow_scope_for_span(diag::Span span) {
    return AllowScope{*this, push_allows_for_span(span)};
  }

  [[nodiscard]] AllowScope allow_scope_for_item(ast::ItemIdx item) {
    return AllowScope{*this, push_item_chain(item)};
  }

  [[nodiscard]] u32 allow_used_count(const ast::LintAllow* entry) const {
    const auto found = allow_used.find(entry);
    return found == allow_used.end() ? 0 : found->second;
  }

  // Whether an active allow entry silences `rule` at `finding_span`,
  // counting every matching entry used. An unused-allow finding is
  // never silenced by the very entry it reports: that entry stays
  // unused, so silencing the rule takes the configuration, not an
  // attribute that only ever silences itself.
  [[nodiscard]] bool allows_rule(std::string_view rule,
                                 diag::Span finding_span) {
    bool silenced = false;
    for (const std::span<const ast::LintAllow>& entries : allow_stack) {
      for (const ast::LintAllow& entry : entries) {
        if (entry.rule != rule) {
          continue;
        }
        if (rule == "unused-allow" && entry.span.file == finding_span.file &&
            entry.span.offset == finding_span.offset &&
            entry.span.length == finding_span.length) {
          continue;
        }
        silenced = true;
        allow_used[&entry] += 1;
      }
    }
    return silenced;
  }

  [[nodiscard]] const ast::ItemNode& item_node(ast::ItemIdx id) const {
    return ast.items[id];
  }
  [[nodiscard]] const ast::ExprNode& expr_node(ast::ExprIdx id) const {
    return ast.exprs[id];
  }
  [[nodiscard]] const ast::StmtNode& stmt_node(ast::StmtIdx id) const {
    return ast.stmts[id];
  }
  [[nodiscard]] const ast::PatternNode& pattern_node(ast::PatternIdx id) const {
    return ast.patterns[id];
  }
  [[nodiscard]] const ast::TypeNode& type_node(ast::TypeIdx id) const {
    return ast.types[id];
  }
  [[nodiscard]] const ast::Block& block(ast::BlockIdx id) const {
    return ast.blocks[id];
  }
  [[nodiscard]] const ast::Literal& literal(ast::LiteralIdx id) const {
    return ast.literals[id];
  }

  // The bytes of the file a span names, or empty for a span the source
  // manager cannot resolve.
  [[nodiscard]] std::string_view file_bytes(diag::Span span) const {
    const std::optional<std::string_view> bytes = sources.bytes(span.file);
    return bytes.has_value() ? *bytes : std::string_view{};
  }

  // The module currently checked.
  [[nodiscard]] const analyzer::ModuleNode& module_node() const {
    return *package.tree.modules[module];
  }

  [[nodiscard]] RuleSetting setting() const {
    return config.setting(rule_index_value);
  }

  [[nodiscard]] bool enabled() const {
    return setting().level != LintLevel::Allow;
  }

  // Reports one finding at a span, composing the message from the
  // catalog. A rule whose level is allow emits nothing: the check still
  // ran, and the config is what decided silence. The severity follows
  // the level, so a deny is an error the run fails on.
  template <i18n::Key K, typename... Args>
  u32 report(diag::Span span, Args&&... args) {
    const LintLevel level = setting().level;
    if (level == LintLevel::Allow) {
      return bag.size();
    }
    // An item's #[allow] sets the rule to the allow level inside the
    // item, so a rule that reports through here needs no suppression
    // code of its own and its label and fix go nowhere. Counting the
    // silencing here is what lets unused-allow tell a used entry
    // from a stale one.
    if (allows_rule(rule->id, span)) {
      return bag.size();
    }
    // A denied rule is an error, and so is every finding when the run
    // asked a warning to fail; an allow already answered above, so a
    // rule the config silenced is not promoted.
    const diag::Severity severity =
        (level == LintLevel::Deny || config.deny_warnings)
            ? diag::Severity::Error
            : diag::Severity::Warning;
    return bag.emit_named<K>(severity, rule->code, rule->id, span,
                             std::forward<Args>(args)...);
  }

  // Attaches a note to a finding already reported, pointing at a second
  // span with a catalog message. Returns the index report() answered so
  // a rule can label what it just emitted; an allow already answered
  // with a size that names nothing.
  template <i18n::Key K, typename... Args>
  void label(u32 finding, diag::Span span, Args&&... args) {
    if (finding >= bag.size()) {
      return;
    }
    fmt::memory_buffer out;
    i18n::format_to<K>(std::back_inserter(out), language,
                       std::forward<Args>(args)...);
    (void)bag.label_composed(finding, span, {out.data(), out.size()});
  }

  // Attaches a repair to a finding already reported: the replacement is
  // the bytes to put where the span is, empty to delete them. A rule
  // offers one only when it is sure of the repair, so the default
  // applicability is machine-applicable; a repair the rule cannot
  // promise spells `MaybeIncorrect` itself, and `alcy lint --fix` leaves
  // it for the reader.
  void fix(u32 finding,
           diag::Span span,
           std::string_view replacement,
           diag::FixKind kind = diag::FixKind::QuickFix,
           diag::Applicability applicability =
               diag::Applicability::MachineApplicable) {
    if (finding >= bag.size()) {
      return;
    }
    (void)bag.attach_fix(finding, diag::Fix{span, replacement, kind},
                         applicability);
  }
};

}  // namespace linter
