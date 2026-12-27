// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pipeline/clean.h"

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diag/bag.h"
#include "doctest/doctest.h"
#include "fpag/base/result.h"
#include "fpag/io/io_util.h"
#include "fpag/io/temp_dir.h"
#include "i18n/language.h"
#include "pipeline/pipeline_context.h"

namespace pipeline {

namespace {

constexpr std::string_view PACKAGE_MANIFEST =
    "[package]\nname = \"demo\"\nversion = \"0.1.0\"\nlicense = \"\"\n\n"
    "[modules]\ninclude = [\"main\"]\n\n"
    "[[bin]]\nname = \"demo\"\npath = \"main.al\"\n";

// The out/ tree a build of the package would have left, written by
// hand: a clean reads the directory's shape, not how it came to be.
bool write_out(io::TempDir& dir, std::string_view package) {
  return dir.write_file(std::string(package) + "/out/.cache/entry.irb",
                        "cache") &&
         dir.write_file(std::string(package) + "/out/x-triple/demo", "exe") &&
         dir.write_file(std::string(package) + "/out/x-triple/demo-test",
                        "test");
}

}  // namespace

TEST_CASE("A clean removes the package's out and names it") {
  io::TempDir dir = io::TempDir::create_unique("alcy_clean_package_");
  CHECK(dir.write_file("proj/alcy.toml", PACKAGE_MANIFEST));
  CHECK(write_out(dir, "proj"));
  PipelineContext ctx{i18n::Language::EnUs};
  base::Result<CleanResult, diag::Reported> cleaned =
      clean_output(ctx, dir.join("proj"), /*cache_only=*/false, /*targets=*/{},
                   /*dry_run=*/false);
  CHECK(cleaned.is_ok());
  if (!cleaned.is_ok()) {
    return;
  }
  CleanResult result = std::move(cleaned).unwrap();
  CHECK(result.paths.size() == 1);
  CHECK(result.paths[0].path == dir.join("proj/out"));
  CHECK(result.paths[0].bytes > 0);
  CHECK(result.bytes == result.paths[0].bytes);
  CHECK_FALSE(io::is_file(dir.join("proj/out/x-triple/demo")));
  std::vector<std::pair<std::string, bool>> left;
  CHECK_FALSE(io::list_directory(dir.join("proj/out"), left));
}

TEST_CASE("A dry run names the removals and removes nothing") {
  io::TempDir dir = io::TempDir::create_unique("alcy_clean_dry_");
  CHECK(dir.write_file("proj/alcy.toml", PACKAGE_MANIFEST));
  CHECK(write_out(dir, "proj"));
  PipelineContext ctx{i18n::Language::EnUs};
  base::Result<CleanResult, diag::Reported> cleaned =
      clean_output(ctx, dir.join("proj"), /*cache_only=*/false,
                   /*targets=*/{}, /*dry_run=*/true);
  CHECK(cleaned.is_ok());
  if (!cleaned.is_ok()) {
    return;
  }
  CleanResult result = std::move(cleaned).unwrap();
  CHECK(result.paths.size() == 1);
  CHECK(result.bytes > 0);
  CHECK(io::is_file(dir.join("proj/out/x-triple/demo")));
  CHECK(io::is_file(dir.join("proj/out/.cache/entry.irb")));
}

TEST_CASE("The cache clean keeps the artifacts") {
  io::TempDir dir = io::TempDir::create_unique("alcy_clean_cache_");
  CHECK(dir.write_file("proj/alcy.toml", PACKAGE_MANIFEST));
  CHECK(write_out(dir, "proj"));
  PipelineContext ctx{i18n::Language::EnUs};
  base::Result<CleanResult, diag::Reported> cleaned =
      clean_output(ctx, dir.join("proj"), /*cache_only=*/true, /*targets=*/{},
                   /*dry_run=*/false);
  CHECK(cleaned.is_ok());
  if (!cleaned.is_ok()) {
    return;
  }
  CleanResult result = std::move(cleaned).unwrap();
  CHECK(result.paths.size() == 1);
  CHECK(result.paths[0].path == dir.join("proj/out/.cache"));
  CHECK(io::is_file(dir.join("proj/out/x-triple/demo")));
  CHECK_FALSE(io::is_file(dir.join("proj/out/.cache/entry.irb")));
}

TEST_CASE("A named triple narrows the removal") {
  io::TempDir dir = io::TempDir::create_unique("alcy_clean_target_");
  CHECK(dir.write_file("proj/alcy.toml", PACKAGE_MANIFEST));
  CHECK(write_out(dir, "proj"));
  CHECK(dir.write_file("proj/out/y-triple/demo", "exe"));
  PipelineContext ctx{i18n::Language::EnUs};
  std::vector<std::string> targets{"y-triple"};
  base::Result<CleanResult, diag::Reported> cleaned =
      clean_output(ctx, dir.join("proj"), /*cache_only=*/false, targets,
                   /*dry_run=*/false);
  CHECK(cleaned.is_ok());
  if (!cleaned.is_ok()) {
    return;
  }
  CleanResult result = std::move(cleaned).unwrap();
  CHECK(result.paths.size() == 1);
  CHECK(result.paths[0].path == dir.join("proj/out/y-triple"));
  CHECK(io::is_file(dir.join("proj/out/x-triple/demo")));
  CHECK(io::is_file(dir.join("proj/out/.cache/entry.irb")));
}

TEST_CASE(
    "A member's clean removes its suite directory and leaves its "
    "siblings") {
  io::TempDir dir = io::TempDir::create_unique("alcy_clean_member_");
  CHECK(dir.write_file("suite/alcy.toml",
                       "[suite]\nname = \"demo\"\nlicense = \"\"\n"
                       "packages = [\"m1\", \"m2\"]\n"));
  CHECK(dir.write_file("suite/m1/alcy.toml", PACKAGE_MANIFEST));
  CHECK(dir.write_file("suite/m2/alcy.toml", PACKAGE_MANIFEST));
  // The artifacts a suite build shares: one directory per member under
  // the suite's out/, beside the cache they store into together. The
  // member's own out/ holds what its standalone builds wrote.
  CHECK(dir.write_file("suite/out/x-triple/m1/m1", "exe"));
  CHECK(dir.write_file("suite/out/x-triple/m2/m2", "exe"));
  CHECK(dir.write_file("suite/out/.cache/entry.irb", "cache"));
  CHECK(dir.write_file("suite/m1/out/standalone", "exe"));
  PipelineContext ctx{i18n::Language::EnUs};
  base::Result<CleanResult, diag::Reported> cleaned = clean_output(
      ctx, dir.join("suite/m1"), /*cache_only=*/false, /*targets=*/{},
      /*dry_run=*/false);
  CHECK(cleaned.is_ok());
  if (!cleaned.is_ok()) {
    return;
  }
  CleanResult result = std::move(cleaned).unwrap();
  CHECK(result.paths.size() == 2);
  CHECK(io::is_file(dir.join("suite/out/x-triple/m2/m2")));
  CHECK(io::is_file(dir.join("suite/out/.cache/entry.irb")));
  CHECK_FALSE(io::is_file(dir.join("suite/out/x-triple/m1/m1")));
  CHECK_FALSE(io::is_file(dir.join("suite/m1/out/standalone")));
}

TEST_CASE("A member cache clean removes the suite's shared cache") {
  io::TempDir dir = io::TempDir::create_unique("alcy_clean_member_cache_");
  CHECK(dir.write_file("suite/alcy.toml",
                       "[suite]\nname = \"demo\"\nlicense = \"\"\n"
                       "packages = [\"m1\", \"m2\"]\n"));
  CHECK(dir.write_file("suite/m1/alcy.toml", PACKAGE_MANIFEST));
  CHECK(dir.write_file("suite/out/x-triple/m1/m1", "exe"));
  CHECK(dir.write_file("suite/out/.cache/entry.irb", "cache"));
  PipelineContext ctx{i18n::Language::EnUs};
  base::Result<CleanResult, diag::Reported> cleaned =
      clean_output(ctx, dir.join("suite/m1"), /*cache_only=*/true,
                   /*targets=*/{}, /*dry_run=*/false);
  CHECK(cleaned.is_ok());
  if (!cleaned.is_ok()) {
    return;
  }
  CleanResult result = std::move(cleaned).unwrap();
  CHECK(result.paths.size() == 1);
  CHECK(result.paths[0].path == dir.join("suite/out/.cache"));
  CHECK(io::is_file(dir.join("suite/out/x-triple/m1/m1")));
  CHECK_FALSE(io::is_file(dir.join("suite/out/.cache/entry.irb")));
}

TEST_CASE("A clean with nothing to remove succeeds with no paths") {
  io::TempDir dir = io::TempDir::create_unique("alcy_clean_empty_");
  CHECK(dir.write_file("proj/alcy.toml", PACKAGE_MANIFEST));
  PipelineContext ctx{i18n::Language::EnUs};
  base::Result<CleanResult, diag::Reported> cleaned =
      clean_output(ctx, dir.join("proj"), /*cache_only=*/false, /*targets=*/{},
                   /*dry_run=*/false);
  CHECK(cleaned.is_ok());
  if (!cleaned.is_ok()) {
    return;
  }
  CleanResult result = std::move(cleaned).unwrap();
  CHECK(result.paths.empty());
  CHECK(result.bytes == 0);
}

}  // namespace pipeline
