// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <string_view>

namespace pipeline {

// The templates, generated from src/pipeline/templates/ by
// tools/embed_templates.py. `{{NAME}}` and `{{OWNER}}` are placeholders;
// `{{RULES}}` in the lint template is the rendered rule table.
std::string_view package_template();
std::string_view package_full_template();
std::string_view project_member_template();
std::string_view project_member_full_template();
std::string_view project_template();
std::string_view project_full_template();
std::string_view main_template();
std::string_view gitignore_template();
std::string_view toolchain_template();
std::string_view profile_template();
std::string_view lint_template();

}  // namespace pipeline
