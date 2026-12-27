// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <string>
#include <string_view>

#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "pipeline/pipeline_context.h"
#include "pipeline/vcs.h"

namespace pipeline {

bool valid_package_name(std::string_view name);

// What happened to the scaffold's .gitignore. An existing file is
// appended to, never rewritten: a file already ignoring the output
// directory is left exactly as it is.
enum class IgnoreFile : u8 {
  // No ignore file was written: `--vcs=none`, or a project member,
  // whose project root owns the ignore file.
  NotWritten,
  Created,
  Appended,
  AlreadyIgnored,
};

// What the scaffold did with the .alcy/ files `--full` writes. A
// file the user already has is left alone; the directory is theirs.
struct ConfigFiles {
  // None present when the scaffold wrote none: not `--full`, or a
  // project member, whose project root owns them.
  u32 kept_existing = 0;
};

// What a scaffold created. `name` is the package or project name; `init`
// derives a package's from the directory rather than being given it, so
// the name is the result and not an argument the caller could already
// have echoed back.
struct TemplateResult {
  std::string name;
  // The project the package joined, spelled `owner/name` or `name`;
  // empty when the package is standalone or the scaffold is a project.
  std::string project;
  IgnoreFile ignore_file = IgnoreFile::NotWritten;
  // How many of the `.alcy/` files `--full` writes already existed
  // and were kept as they were. Zero otherwise.
  u32 kept_config_files = 0;
};

using NewResult = base::Result<TemplateResult, i32>;

// Creates the directory and writes alcy.toml, main.al, and (unless the
// package joins a project) .gitignore. A path with slashes creates the
// directories it names, the package name is its last segment, and the
// package joins the nearest ancestor project when one encloses it
// `full` writes every configurable manifest key and the package's
// `.alcy/` files. `lint_rules` is the rendered `[rules]` body; the
// pipeline does not reach into the linter's rule registry.
NewResult create_new_package(PipelineContext& ctx,
                             std::string_view input,
                             Vcs vcs,
                             bool full = false,
                             std::string_view lint_rules = {});

// Creates alcy.toml and main.al inside an existing directory, deriving
// the package name from the directory itself; "." means the process's
// own directory. A package created inside a project joins it, like
// create_new_package.
NewResult init_package(PipelineContext& ctx,
                       std::string_view input,
                       Vcs vcs,
                       bool full = false,
                       std::string_view lint_rules = {});

// Creates a project manifest. `new` makes the directory, named after the
// project unless input names one; `init` writes into an existing
// directory. `spec` is `<name>` or `<owner>/<name>`, each segment
// validated like a package name.
NewResult create_new_project(PipelineContext& ctx,
                             std::string_view input,
                             std::string_view spec,
                             Vcs vcs,
                             bool full = false,
                             std::string_view lint_rules = {});

NewResult init_project(PipelineContext& ctx,
                       std::string_view input,
                       std::string_view spec,
                       Vcs vcs,
                       bool full = false,
                       std::string_view lint_rules = {});

}  // namespace pipeline
