// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <string>
#include <string_view>
#include <utility>

#include "diag/bag.h"
#include "doctest/doctest.h"
#include "fpag/io/temp_dir.h"
#include "i18n/language.h"
#include "path/path.h"
#include "pipeline/artifact.h"
#include "pipeline/pipeline_context.h"
#include "pkg/toolchain.h"

namespace pipeline {

TEST_CASE("A package takes its config from an enclosing project root") {
  io::TempDir dir = io::TempDir::create_unique("alcy_config_lookup_test_");
  const std::string root = dir.join("tools");
  CHECK(dir.make_dir("tools/cli/.alcy"));
  const std::string config = "linker = \"project-linker\"\n";
  CHECK(dir.write_file("tools/.alcy/toolchain.toml", config));

  PipelineContext ctx{i18n::Language::EnUs};
  base::Result<path::Path, path::PathError> package =
      path::Path::from_native(dir.join("tools/cli"));
  CHECK(package.is_ok());
  if (package.is_err()) {
    return;
  }
  base::Result<pkg::Toolchain, diag::Reported> toolchain =
      load_toolchain(ctx, std::move(package).unwrap());
  CHECK(toolchain.is_ok());
  if (toolchain.is_ok()) {
    CHECK(std::move(toolchain).unwrap().linker == "project-linker");
  }
}

TEST_CASE("A package's own config replaces the project's") {
  io::TempDir dir = io::TempDir::create_unique("alcy_config_override_test_");
  CHECK(dir.make_dir("tools/cli/.alcy"));
  CHECK(dir.write_file("tools/.alcy/toolchain.toml",
                       "linker = \"project-linker\"\n"));
  CHECK(dir.write_file("tools/cli/.alcy/toolchain.toml",
                       "linker = \"package-linker\"\n"));

  PipelineContext ctx{i18n::Language::EnUs};
  base::Result<path::Path, path::PathError> package =
      path::Path::from_native(dir.join("tools/cli"));
  CHECK(package.is_ok());
  if (package.is_err()) {
    return;
  }
  base::Result<pkg::Toolchain, diag::Reported> toolchain =
      load_toolchain(ctx, std::move(package).unwrap());
  CHECK(toolchain.is_ok());
  if (toolchain.is_ok()) {
    CHECK(std::move(toolchain).unwrap().linker == "package-linker");
  }
}

}  // namespace pipeline
