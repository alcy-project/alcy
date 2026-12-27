// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pipeline/std_select.h"

#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "diag/bag.h"
#include "diag/origin.h"
#include "fpag/base/result.h"
#include "i18n/messages.h"
#include "pipeline/diag_code.h"
#include "pipeline/embedded_std.h"
#include "pkg/manifest.h"

namespace pipeline {

namespace {

template <i18n::Key K, typename... Args>
u32 emit_std(diag::DiagBag& bag,
             const std::optional<diag::Origin>& origin,
             Args&&... args) {
  diag::DiagnosticBuilder builder = bag.build<K>(std::forward<Args>(args)...);
  if (origin.has_value()) {
    builder.primary(*origin);
  }
  return builder.emit();
}

// The embedded project this selection resolves against. Only `alcy/std`
// is embedded; anything else needs a registry the compiler does not
// have yet.
constexpr std::string_view STD_OWNER = "alcy";
constexpr std::string_view STD_PROJECT = "std";

const StdPackageDeps* find_member(std::string_view name) {
  for (usize i = 0; i < STD_PACKAGE_COUNT; ++i) {
    if (STD_PACKAGE_DEPS[i].name == name) {
      return &STD_PACKAGE_DEPS[i];
    }
  }
  return nullptr;
}

bool is_selected_member(const std::vector<std::string_view>& members,
                        std::string_view name) {
  for (std::string_view member : members) {
    if (member == name) {
      return true;
    }
  }
  return false;
}

}  // namespace

base::Result<StdSelection, diag::Reported> resolve_std_selection(
    std::span<const pkg::Dependency> deps,
    std::string_view enclosing_owner,
    std::string_view enclosing_project,
    diag::DiagBag& bag) {
  StdSelection selection;
  bool globbed = false;
  std::string_view glob_spec;
  std::optional<diag::Origin> glob_origin;
  for (const pkg::Dependency& dep : deps) {
    // A bare name is a local directory, resolved by inclusion through
    // pkg rather than selected here.
    if (dep.owner.empty()) {
      continue;
    }
    const bool embedded = dep.owner == STD_OWNER &&
                          (dep.project.empty() || dep.project == STD_PROJECT);
    if (!embedded) {
      if (dep.source == pkg::DependencySource::Path) {
        continue;
      }
      // A member naming its own project's siblings has no source to
      // spell: the loader reads them from the project the package sits
      // in, which is where the sibling already is.
      if (dep.source == pkg::DependencySource::Unspecified &&
          !enclosing_project.empty() && dep.owner == enclosing_owner &&
          dep.project == enclosing_project) {
        continue;
      }
      if (dep.source == pkg::DependencySource::Unspecified) {
        (void)emit_std<i18n::Key::PipelineDependencyNamesNoSource>(
            bag, dep.origin, DiagCode::NotImplemented, dep.spec);
        return base::make_err(diag::Reported{});
      }
      (void)emit_std<i18n::Key::PipelineDependencyNeedsFetcher>(
          bag, dep.origin, DiagCode::NotImplemented, dep.spec);
      return base::make_err(diag::Reported{});
    }
    // The standard library is embedded, so a source beside the name is
    // always a mistake rather than a pin.
    if (dep.source != pkg::DependencySource::Unspecified) {
      (void)emit_std<i18n::Key::PipelineDependencyIsEmbeddedStd>(
          bag, dep.origin, DiagCode::NotImplemented, dep.spec);
      return base::make_err(diag::Reported{});
    }
    if (dep.project.empty()) {
      // Only an embedded dependency reaches here: anything else left
      // above, and an embedded one always takes no source. Two segments
      // name a package rather than a member, so `alcy/std` and
      // `alcy/core` are misspellings with an obvious fix each, and a
      // name that is not a member has no fix to offer.
      if (dep.member == STD_PROJECT) {
        (void)emit_std<i18n::Key::PipelineStdIsAProject>(
            bag, dep.origin, DiagCode::NotImplemented);
        return base::make_err(diag::Reported{});
      }
      if (find_member(dep.member) != nullptr) {
        (void)emit_std<i18n::Key::PipelineDependencyIsAStdMember>(
            bag, dep.origin, DiagCode::NotImplemented, dep.spec, dep.member);
        return base::make_err(diag::Reported{});
      }
      (void)emit_std<i18n::Key::PipelineDependencyNotAStdMember>(
          bag, dep.origin, DiagCode::NotImplemented, dep.spec);
      return base::make_err(diag::Reported{});
    }
    if (dep.project_glob) {
      globbed = true;
      glob_spec = dep.spec;
      glob_origin = dep.origin;
      if (selection.project_heads.empty()) {
        selection.project_heads.emplace_back(
            dep.project, dep.as.empty() ? dep.project : dep.as);
      }
      continue;
    }
    if (find_member(dep.member) == nullptr) {
      (void)emit_std<i18n::Key::PipelineDependencyNotAStdMember>(
          bag, dep.origin, DiagCode::NotImplemented, dep.spec);
      return base::make_err(diag::Reported{});
    }
    if (selection.project_heads.empty() ||
        selection.project_heads.front().first != dep.project) {
      // The first line that names the project binds its head; the rest
      // of the closure lives under it.
      if (selection.project_heads.empty()) {
        selection.project_heads.emplace_back(
            dep.project, dep.as.empty() ? dep.project : dep.as);
      }
    }
    if (!is_selected_member(selection.members, dep.member)) {
      selection.members.push_back(dep.member);
    }
  }
  if (globbed) {
    for (usize i = 0; i < STD_PACKAGE_COUNT; ++i) {
      std::string_view member(STD_PACKAGE_DEPS[i].name);
      if (is_selected_member(selection.members, member)) {
        // A glob overlapping a named member would stage it twice over:
        // one spelling has to go.
        (void)emit_std<i18n::Key::PipelineDependencyOverlaps>(
            bag, glob_origin, DiagCode::NotImplemented, glob_spec, member);
        return base::make_err(diag::Reported{});
      }
      selection.members.push_back(member);
    }
  }
  // Closure is explicit: a selected member's dependencies must be
  // selected too, never pulled silently. One run names the whole missing
  // closure - every member the selection reaches, directly or through
  // another missing member - rather than the first edge it finds.
  std::vector<std::pair<std::string_view, std::string_view>> missing;
  const auto already_missing = [&missing](std::string_view need) {
    for (const auto& entry : missing) {
      if (entry.second == need) {
        return true;
      }
    }
    return false;
  };
  std::vector<std::string_view> work(selection.members);
  for (usize at = 0; at < work.size(); ++at) {
    const std::string_view member = work[at];
    const StdPackageDeps* info = find_member(member);
    for (u64 i = 0; i < info->dep_count; ++i) {
      const std::string_view need(info->deps[i]);
      if (is_selected_member(selection.members, need) ||
          already_missing(need)) {
        continue;
      }
      missing.emplace_back(member, need);
      work.push_back(need);
    }
  }
  if (!missing.empty()) {
    const auto member_origin = [&deps](std::string_view member) {
      for (const pkg::Dependency& dep : deps) {
        if (!dep.project_glob && dep.member == member) {
          return dep.origin;
        }
      }
      return std::optional<diag::Origin>{};
    };
    for (const auto& entry : missing) {
      (void)emit_std<i18n::Key::PipelineStdPackageRequiresProject>(
          bag, member_origin(entry.first), DiagCode::NotImplemented,
          entry.first, entry.second);
    }
    return base::make_err(diag::Reported{});
  }
  return base::make_ok(std::move(selection));
}

}  // namespace pipeline
