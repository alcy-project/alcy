// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <string>

namespace cli {

// The `[rules]` body of a full scaffold's lint.toml, derived from the
// registered rule table so a new rule appears without editing a template.
std::string full_lint_rules();

}  // namespace cli
