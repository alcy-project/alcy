// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "diag/bag.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "pipeline/embedded_std.h"
#include "pkg/manifest.h"

namespace pipeline {

// The members of the embedded project a build stages, by member name.
// Views borrow the generated tables, so no arena is involved and the
// selection outlives any context.
struct StdSelection {
  std::vector<std::string_view> members;
  // The namespace head each project in the selection binds under: the
  // project's name, or the first dependency line's `as` override. A
  // selection holds at most the embedded project today.
  std::vector<std::pair<std::string_view, std::string_view>> project_heads;
};

// Resolves manifest dependencies against the embedded `alcy/std`
// project. A project glob expands to every member; a bare project, an
// unknown project or member, a glob overlapping a member, and a selection
// whose dependency closure is incomplete are all errors. Registry and
// git sources parse but have no fetcher yet, so they are rejected with
// the reason rather than misread. One-segment path entries are left
// alone: they resolve by inclusion through pkg, as before. A project
// specifier that names `enclosing` - the project the package being
// resolved sits in, with no source of its own - is left alone the same
// way: the dependency loader reads the member from the project root.
base::Result<StdSelection, diag::Reported> resolve_std_selection(
    std::span<const pkg::Dependency> deps,
    std::string_view enclosing_owner,
    std::string_view enclosing_project,
    diag::DiagBag& bag);

// Every embedded member, for single-file builds and tests: the default
// selection names the whole project.
inline StdSelection full_std_selection() {
  StdSelection selection;
  for (usize i = 0; i < STD_PACKAGE_COUNT; ++i) {
    selection.members.emplace_back(STD_PACKAGE_DEPS[i].name);
  }
  return selection;
}

}  // namespace pipeline
