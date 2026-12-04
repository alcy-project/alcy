// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "cli/full_rules.h"

#include <fmt/format.h>

#include <string>

#include "linter/level.h"
#include "linter/rule.h"

namespace cli {

std::string full_lint_rules() {
  std::string out;
  for (const linter::Rule& rule : linter::all_rules()) {
    out += fmt::format("{} = \"{}\"\n", rule.id,
                       linter::lint_level_name(rule.default_level));
  }
  return out;
}

}  // namespace cli
