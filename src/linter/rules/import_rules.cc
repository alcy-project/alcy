// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <algorithm>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "analyzer/resolve.h"
#include "ast/ast.h"
#include "diag/diagnostic.h"
#include "diag/span.h"
#include "fpag/base/numeric.h"
#include "i18n/messages.h"
#include "linter/context.h"
#include "linter/rules/rules.h"
#include "linter/usage.h"

namespace linter::rules {

namespace {

// The local name a use introduces, and the span a reader looks at.
std::string_view local_name(const LintContext& ctx,
                            const ast::ItemUse& use,
                            diag::Span* span) {
  if (use.has_alias) {
    *span = use.alias.span;
    return use.alias.name;
  }
  if (!use.path.is_valid()) {
    return {};
  }
  const ast::Path& path = ctx.ast.paths[use.path];
  if (path.segments.empty()) {
    return {};
  }
  *span = path.segments.back().span;
  return path.segments.back().name;
}

// The name a use's own path references, when it references one: a
// multi-segment path is rooted in something already in scope, and so is
// a one-segment path that renames what it names. A one-segment use with
// no alias is a declaration and references nothing.
std::string_view referenced_head(const LintContext& ctx,
                                 const ast::ItemUse& use) {
  if (!use.path.is_valid()) {
    return {};
  }
  const ast::Path& path = ctx.ast.paths[use.path];
  if (path.segments.empty() || (path.segments.size() == 1 && !use.has_alias)) {
    return {};
  }
  return path.segments.front().name;
}

}  // namespace

void RedundantImport::run(LintContext& ctx) {
  // The resolver marked the imports that name exactly what the prelude
  // put in scope; the module's own uses are what the reader wrote, and
  // the match between the two is by the name the use introduces. A name
  // no path spells is unused-import's finding, so only a used import
  // reads as redundant here.
  if (ctx.usage_index == nullptr) {
    return;
  }
  const std::span<const std::string_view> used = ctx.usage_index->names;
  const std::span<const std::string_view> ignore = ctx.setting().ignore;
  const analyzer::ModuleNode& module = ctx.module_node();
  for (const ast::ItemIdx item : module.items) {
    const ast::ItemNode& node = ctx.ast.items[item];
    if (node.kind != ast::ItemKind::Use || node.is_pub) {
      continue;
    }
    const ast::ItemUse& use = node.payload.get<ast::ItemUse>();
    diag::Span name_span{};
    const std::string_view name = local_name(ctx, use, &name_span);
    if (name.empty() || name == "_") {
      continue;
    }
    if (std::find(ignore.begin(), ignore.end(), name) != ignore.end()) {
      continue;
    }
    if (!std::binary_search(used.begin(), used.end(), name)) {
      continue;
    }
    bool redundant = false;
    for (const analyzer::Import& import : module.imports) {
      if (import.redundant_prelude && import.name == name) {
        redundant = true;
        break;
      }
    }
    if (!redundant) {
      continue;
    }
    const LintContext::AllowScope scope = ctx.allow_scope_for_item(item);
    const u32 finding =
        ctx.report<i18n::Key::LintRedundantImport>(name_span, name);
    ctx.label<i18n::Key::LintRedundantImportHelp>(finding, name_span);
    // The repair removes the whole item and the newline that ends it
    // when it is alone on its line, so the fix leaves no blank line.
    diag::Span removal = node.span;
    const std::optional<std::string_view> bytes =
        ctx.sources.bytes(node.span.file);
    if (bytes.has_value()) {
      const usize end = node.span.offset + node.span.length;
      if (end < bytes->size() && (*bytes)[end] == '\n') {
        removal.length += 1;
      }
    }
    ctx.fix(finding, removal, "");
  }
}

void UnusedImport::run(LintContext& ctx) {
  if (ctx.usage_index == nullptr) {
    return;
  }
  // The engine sorted the heads once before any rule ran. Duplicates
  // do not change a binary-search answer, so no copy is needed here.
  const std::span<const std::string_view> used = ctx.usage_index->names;

  struct Use {
    ast::ItemIdx item;
    ast::ItemUse use;
  };
  std::vector<Use> uses;
  const analyzer::ModuleNode& module = ctx.module_node();
  for (const ast::ItemIdx item : module.items) {
    const ast::ItemNode& node = ctx.ast.items[item];
    if (node.kind == ast::ItemKind::Use) {
      uses.push_back(Use{item, node.payload.get<ast::ItemUse>()});
    }
  }

  // Findings are collected before anything is reported: imports left
  // unused together read as one diagnostic whose snippet carries every
  // span, not as one diagnostic per line repeating the header, the
  // help and the fix note.
  struct Finding {
    diag::Span name_span;
    diag::Span removal;
    std::string_view name;
  };
  std::vector<Finding> findings;
  for (const Use& entry : uses) {
    const ast::ItemNode& node = ctx.ast.items[entry.item];
    // A public import re-exports what it names; the module's surface is
    // a use even when no path inside the module spells it.
    if (node.is_pub) {
      continue;
    }
    diag::Span name_span{};
    const std::string_view name = local_name(ctx, entry.use, &name_span);
    // An underscore alias imports for resolution's sake, not for a name
    // the module reads.
    if (name.empty() || name == "_") {
      continue;
    }
    const std::span<const std::string_view> ignore = ctx.setting().ignore;
    if (std::find(ignore.begin(), ignore.end(), name) != ignore.end()) {
      continue;
    }
    const bool from_path = std::binary_search(used.begin(), used.end(), name);
    bool from_another_use = false;
    for (const Use& other : uses) {
      if (other.item == entry.item) {
        continue;
      }
      if (referenced_head(ctx, other.use) == name) {
        from_another_use = true;
        break;
      }
    }
    if (from_path || from_another_use) {
      continue;
    }
    // The item's own #[allow] answers for its finding alone, so a
    // group carries only the items whose scopes did not silence them.
    const LintContext::AllowScope scope = ctx.allow_scope_for_item(entry.item);
    if (ctx.allows_rule("unused-import", name_span)) {
      continue;
    }
    // The repair removes the whole item and the newline that ends it
    // when it is alone on its line, so the fix leaves no blank line.
    diag::Span removal = node.span;
    const std::optional<std::string_view> bytes =
        ctx.sources.bytes(node.span.file);
    if (bytes.has_value()) {
      const usize end = node.span.offset + node.span.length;
      if (end < bytes->size() && (*bytes)[end] == '\n') {
        removal.length += 1;
      }
    }
    findings.push_back(Finding{name_span, removal, name});
  }
  if (findings.empty()) {
    return;
  }

  if (findings.size() == 1) {
    const Finding& only = findings.front();
    const u32 finding =
        ctx.report<i18n::Key::LintUnusedImport>(only.name_span, only.name);
    ctx.fix(finding, only.removal, "");
    return;
  }

  std::string joined;
  for (const Finding& entry : findings) {
    if (!joined.empty()) {
      joined += ", ";
    }
    joined += entry.name;
  }
  const u32 finding = ctx.report<i18n::Key::LintUnusedImportGroup>(
      findings.front().name_span, joined);
  // Every span in the group reads the same way: the caret line carries
  // the label the related spans carry, so no line depends on the header
  // above it.
  (void)ctx.bag.label_primary(
      finding, i18n::text<i18n::Key::LintUnusedImportLabel>(ctx.language));
  for (usize i = 1; i < findings.size(); ++i) {
    ctx.label<i18n::Key::LintUnusedImportLabel>(finding, findings[i].name_span);
  }
  std::vector<diag::TextEdit> edits;
  edits.reserve(findings.size());
  for (const Finding& entry : findings) {
    edits.push_back(diag::TextEdit{entry.removal, {}});
  }
  (void)ctx.bag.attach_suggestion(
      finding,
      diag::Suggestion{
          .message = i18n::text<i18n::Key::LintUnusedImportFix>(ctx.language),
          .kind = diag::FixKind::QuickFix,
          .applicability = diag::Applicability::MachineApplicable},
      edits);
}

}  // namespace linter::rules
