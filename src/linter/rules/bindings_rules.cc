// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <span>
#include <string_view>
#include <vector>

#include "diag/span.h"
#include "fpag/base/numeric.h"
#include "i18n/messages.h"
#include "linter/bindings.h"
#include "linter/context.h"
#include "linter/rules/rules.h"

namespace linter::rules {

namespace {

// Names a reader never wants flagged: the language's own receivers and
// any binding whose author already said it is deliberate with a leading
// underscore. The wildcard pattern binds nothing and does not reach
// here.
bool skipped_name(std::span<const std::string_view> ignore,
                  std::string_view name) {
  if (!name.empty() && name[0] == '_') {
    return true;
  }
  if (name == "self" || name == "Self" || name == "super" ||
      name == "package") {
    return true;
  }
  for (const std::string_view entry : ignore) {
    if (entry == name) {
      return true;
    }
  }
  return false;
}

// A shadowed binding carries the desugarer's freshening suffix; the
// reader wrote the part before it.
std::string_view source_spelling(std::string_view name) {
  const usize dollar = name.find('$');
  return dollar == std::string_view::npos ? name : name.substr(0, dollar);
}

// One binding a rule may report: the span the snippet marks and the
// spelling the header lists.
struct BindingFinding {
  diag::Span span;
  std::string_view name;
};

// Reports the findings a binding rule collected. A single finding
// keeps the rule's own header, which reads the way one finding always
// has; several read as one diagnostic whose snippet marks every span,
// and a per-finding help sits beside the primary span once.
template <i18n::Key SingleKey, i18n::Key GroupKey, i18n::Key LabelKey>
void report_bindings(LintContext& ctx,
                     const std::vector<BindingFinding>& findings,
                     bool with_help) {
  if (findings.empty()) {
    return;
  }
  if (findings.size() == 1) {
    const u32 finding =
        ctx.report<SingleKey>(findings.front().span, findings.front().name);
    if (with_help) {
      ctx.label<i18n::Key::LintUnusedVariableHelp>(finding,
                                                   findings.front().span);
    }
    return;
  }
  std::vector<GroupMember> members;
  members.reserve(findings.size());
  for (const BindingFinding& entry : findings) {
    members.push_back(GroupMember{entry.span, entry.name});
  }
  const u32 finding = report_group<GroupKey, LabelKey>(ctx, members);
  if (with_help) {
    ctx.label<i18n::Key::LintUnusedVariableHelp>(finding, members.front().span);
  }
}

void report_shadow(LintContext& ctx,
                   std::span<const std::string_view> ignore,
                   const BindingUse& binding) {
  const std::string_view source = source_spelling(binding.name);
  if (!binding.is_shadowed || skipped_name(ignore, source)) {
    return;
  }
  const LintContext::AllowScope scope = ctx.allow_scope_for_span(binding.span);
  ctx.report<i18n::Key::LintShadow>(binding.span, source);
}

}  // namespace

void UnusedVariable::run(LintContext& ctx) {
  if (ctx.binding_index == nullptr) {
    return;
  }
  const std::span<const std::string_view> ignore = ctx.setting().ignore;
  // Findings are collected before anything is reported: bindings left
  // unused together read as one diagnostic whose snippet marks every
  // span, not as one diagnostic per binding repeating the header and
  // the help. A parameter reads as its own kind - the header names
  // parameters, the group of variables does not mix them in.
  std::vector<BindingFinding> variables;
  std::vector<BindingFinding> parameters;
  for (const BindingUse& binding : ctx.binding_index->bindings) {
    const std::string_view source = source_spelling(binding.name);
    // A block-scoped use is unused-import's finding, not this rule's.
    if (binding.is_import || binding.reads != 0 ||
        skipped_name(ignore, source)) {
      continue;
    }
    const LintContext::AllowScope scope =
        ctx.allow_scope_for_span(binding.span);
    const bool silenced = ctx.allows_rule("unused-variable", binding.span);
    if (binding.is_param) {
      if (!silenced) {
        parameters.push_back(BindingFinding{binding.span, source});
      }
      continue;
    }
    if (!silenced) {
      variables.push_back(BindingFinding{binding.span, source});
    }
  }
  report_bindings<i18n::Key::LintUnusedVariable,
                  i18n::Key::LintUnusedVariableGroup,
                  i18n::Key::LintUnusedVariableLabel>(ctx, variables, true);
  report_bindings<i18n::Key::LintUnusedParameter,
                  i18n::Key::LintUnusedParameterGroup,
                  i18n::Key::LintUnusedParameterLabel>(ctx, parameters, false);
}

void UnusedMut::run(LintContext& ctx) {
  if (ctx.binding_index == nullptr) {
    return;
  }
  const std::span<const std::string_view> ignore = ctx.setting().ignore;
  std::vector<BindingFinding> findings;
  for (const BindingUse& binding : ctx.binding_index->bindings) {
    // A binding no one reads is unused-variable's finding; reporting
    // the mut beside it says the same thing twice.
    if (!binding.is_mut || binding.reads == 0 || binding.mutations != 0) {
      continue;
    }
    const std::string_view source = source_spelling(binding.name);
    if (skipped_name(ignore, source)) {
      continue;
    }
    const LintContext::AllowScope scope =
        ctx.allow_scope_for_span(binding.span);
    if (ctx.allows_rule("unused-mut", binding.span)) {
      continue;
    }
    findings.push_back(BindingFinding{binding.span, source});
  }
  report_bindings<i18n::Key::LintUnusedMut, i18n::Key::LintUnusedMutGroup,
                  i18n::Key::LintUnusedMutLabel>(ctx, findings, false);
}

void Shadow::run(LintContext& ctx) {
  if (ctx.binding_index == nullptr) {
    return;
  }
  const std::span<const std::string_view> ignore = ctx.setting().ignore;
  for (const BindingUse& binding : ctx.binding_index->bindings) {
    report_shadow(ctx, ignore, binding);
  }
}

}  // namespace linter::rules
