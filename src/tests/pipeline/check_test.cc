// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pipeline/check.h"

#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "analyzer/resolve.h"
#include "codegen/target.h"
#include "diag/bag.h"
#include "diag/diagnostic.h"
#include "doctest/doctest.h"
#include "fpag/base/result.h"
#include "fpag/io/temp_dir.h"
#include "i18n/language.h"
#include "ir/type.h"
#include "path/path.h"
#include "pipeline/pipeline_context.h"
#include "pipeline/std_select.h"
#include "pipeline/std_stage.h"
#include "source/source.h"

namespace pipeline {

namespace {

// A package with both halves over one module selection. `package::`
// resolves at a tree's root, so the binary's tree and the library's
// tree answer its calls differently: a problem rooted in one is
// invisible from the other.
constexpr std::string_view SHARED_MANIFEST =
    "[package]\nname = \"app\"\nversion = \"0.1.0\"\nlicense = \"\"\n\n"
    "[modules]\ninclude = [\"main\", \"lib\"]\n\n"
    "[[bin]]\npath = \"main.al\"\n\n"
    "[lib]\npath = \"lib.al\"\n";

base::Result<io::TempDir, diag::Reported> make_package(std::string_view main,
                                                       std::string_view lib) {
  io::TempDir dir = io::TempDir::create_unique("alcy_check_test_");
  const bool setup = dir.write_file("proj/alcy.toml", SHARED_MANIFEST) &&
                     dir.write_file("proj/main.al", main) &&
                     dir.write_file("proj/lib.al", lib);
  if (!setup) {
    return base::make_err(diag::Reported{});
  }
  return base::make_ok(std::move(dir));
}

base::Result<CheckOutcome, diag::Reported> check_dir(PipelineContext& ctx,
                                                     const io::TempDir& dir) {
  base::Result<path::Path, path::PathError> root =
      path::Path::from_native(dir.join("proj"));
  if (root.is_err()) {
    return base::make_err(diag::Reported{});
  }
  const path::Path root_path = std::move(root).unwrap();
  base::Result<source::FileId, source::SourceError> manifest =
      ctx.sources.load(root_path.join("alcy.toml").as_view());
  if (manifest.is_err()) {
    return base::make_err(diag::Reported{});
  }
  return check_package(ctx, root_path, std::move(manifest).unwrap(),
                       "alcy.toml");
}

// A suite with one member whose identity it inherits: the member
// spells the markers instead of values.
constexpr std::string_view SUITE_MANIFEST =
    "[suite]\nname = \"tools\"\nowner = \"acme\"\nversion = \"1.2.3\"\n"
    "license = \"MIT\"\npackages = [\"cli\"]\n";

constexpr std::string_view MEMBER_MANIFEST =
    "[package]\nname = \"cli\"\nversion.suite = true\n"
    "license.suite = true\n\n"
    "[modules]\ninclude = [\"*\"]\n\n"
    "[[bin]]\npath = \"main.al\"\n";

// Writes the suite and its member under `tools/`; false on I/O failure.
bool write_tools_suite(io::TempDir& dir) {
  return dir.write_file("tools/alcy.toml", SUITE_MANIFEST) &&
         dir.write_file("tools/cli/alcy.toml", MEMBER_MANIFEST) &&
         dir.write_file("tools/cli/main.al",
                        "fn main() -> i32 {\n  ret 0\n}\n");
}

base::Result<source::FileId, source::SourceError> load_manifest(
    PipelineContext& ctx,
    const path::Path& dir) {
  return ctx.sources.load(dir.join("alcy.toml").as_view());
}

}  // namespace

TEST_CASE("Checking a suite covers every member and their inheritance") {
  io::TempDir dir = io::TempDir::create_unique("alcy_check_suite_test_");
  CHECK(write_tools_suite(dir));

  PipelineContext ctx{i18n::Language::EnUs};
  base::Result<path::Path, path::PathError> root =
      path::Path::from_native(dir.join("tools"));
  CHECK(root.is_ok());
  if (root.is_err()) {
    return;
  }
  const path::Path suite_root = std::move(root).unwrap();
  base::Result<source::FileId, source::SourceError> manifest =
      load_manifest(ctx, suite_root);
  CHECK(manifest.is_ok());
  if (manifest.is_err()) {
    return;
  }
  base::Result<CheckOutcome, diag::Reported> result =
      check_suite(ctx, suite_root, std::move(manifest).unwrap(), "alcy.toml");
  CHECK(result.is_ok());
  CHECK(!ctx.bag.has_errors());
  if (result.is_ok()) {
    const CheckOutcome counted = std::move(result).unwrap();
    CHECK(counted.file_count == 1);
    CHECK(counted.function_count == 1);
  }
}

TEST_CASE("Checking a member alone resolves the suite above it") {
  io::TempDir dir = io::TempDir::create_unique("alcy_check_member_test_");
  CHECK(write_tools_suite(dir));

  PipelineContext ctx{i18n::Language::EnUs};
  base::Result<path::Path, path::PathError> root =
      path::Path::from_native(dir.join("tools/cli"));
  CHECK(root.is_ok());
  if (root.is_err()) {
    return;
  }
  const path::Path member_root = std::move(root).unwrap();
  base::Result<source::FileId, source::SourceError> manifest =
      load_manifest(ctx, member_root);
  CHECK(manifest.is_ok());
  if (manifest.is_err()) {
    return;
  }
  base::Result<CheckOutcome, diag::Reported> result = check_package(
      ctx, member_root, std::move(manifest).unwrap(), "alcy.toml");
  CHECK(result.is_ok());
  CHECK(!ctx.bag.has_errors());
}

TEST_CASE("An inherited key with no suite to resolve is refused") {
  io::TempDir dir = io::TempDir::create_unique("alcy_check_orphan_test_");
  const bool setup =
      dir.write_file("proj/alcy.toml", MEMBER_MANIFEST) &&
      dir.write_file("proj/main.al", "fn main() -> i32 {\n  ret 0\n}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  base::Result<path::Path, path::PathError> root =
      path::Path::from_native(dir.join("proj"));
  CHECK(root.is_ok());
  if (root.is_err()) {
    return;
  }
  const path::Path root_path = std::move(root).unwrap();
  PipelineContext ctx{i18n::Language::EnUs};
  base::Result<source::FileId, source::SourceError> manifest =
      load_manifest(ctx, root_path);
  CHECK(manifest.is_ok());
  if (manifest.is_err()) {
    return;
  }
  CHECK(check_package(ctx, root_path, std::move(manifest).unwrap(), "alcy.toml")
            .is_err());
  CHECK(ctx.bag.has_errors());
}

TEST_CASE("Check sees an error only the library's tree carries") {
  // The binary's root defines `helper`, the library's root calls it
  // through `package::`. In the library's tree the root is lib.al, so
  // the call is unresolved; checking the binary's tree alone would miss
  // it, which is what a build then reported.
  base::Result<io::TempDir, diag::Reported> made = make_package(
      "fn helper() -> i32 {\n  ret 1\n}\n\n"
      "fn main() -> i32 {\n  ret 0\n}\n",
      "pub fn double(x: i32) -> i32 {\n  ret package::helper() + x\n}\n");
  CHECK(made.is_ok());
  if (made.is_err()) {
    return;
  }
  const io::TempDir dir = std::move(made).unwrap();

  PipelineContext ctx{i18n::Language::EnUs};
  CHECK(check_dir(ctx, dir).is_err());
  CHECK(ctx.bag.has_errors());
  bool named = false;
  ctx.bag.for_each([&](const diag::Diagnostic& diagnostic) {
    named = named || diagnostic.message == "Unresolved value 'helper'";
  });
  CHECK(named);
}

TEST_CASE("Check reports one warning for a problem both trees share") {
  // Both trees lower main.al - as the root once and as a module once -
  // so the unreachable statement is found twice. A reader sees it once.
  base::Result<io::TempDir, diag::Reported> made = make_package(
      "fn tick() {}\n\n"
      "fn main() {\n  ret\n  tick()\n}\n",
      "pub fn double(x: i32) -> i32 {\n  ret x + x\n}\n");
  CHECK(made.is_ok());
  if (made.is_err()) {
    return;
  }
  const io::TempDir dir = std::move(made).unwrap();

  PipelineContext ctx{i18n::Language::EnUs};
  base::Result<CheckOutcome, diag::Reported> outcome = check_dir(ctx, dir);
  CHECK(outcome.is_ok());
  CHECK(!ctx.bag.has_errors());
  CHECK(ctx.bag.warning_count() == 1);
}

TEST_CASE("Check reports an uncaptured use") {
  // A capture list is checked against the declared modes; a use of
  // an outer local that the list does not name reports.
  base::Result<io::TempDir, diag::Reported> made = make_package(
      "fn main() -> i32 {\n  t := 1\n  f := (a: i32) -> a + t\n  ret f(0)\n}\n",
      "pub fn double(x: i32) -> i32 {\n  ret x + x\n}\n");
  CHECK(made.is_ok());
  if (made.is_err()) {
    return;
  }
  const io::TempDir dir = std::move(made).unwrap();

  PipelineContext ctx{i18n::Language::EnUs};
  CHECK(check_dir(ctx, dir).is_err());
  CHECK(ctx.bag.has_errors());
  bool named = false;
  ctx.bag.for_each([&](const diag::Diagnostic& diagnostic) {
    named =
        named || diagnostic.message ==
                     "Use of 't' is not captured; add it to the capture list";
  });
  CHECK(named);
}

TEST_CASE("Check runs a closure that captures") {
  base::Result<io::TempDir, diag::Reported> made = make_package(
      "fn main() -> i32 {\n  t := 1\n  f := [&t] (a: i32) -> a + t\n  ret "
      "f(0)\n}\n",
      "pub fn double(x: i32) -> i32 {\n  ret x + x\n}\n");
  CHECK(made.is_ok());
  if (made.is_err()) {
    return;
  }
  const io::TempDir dir = std::move(made).unwrap();

  PipelineContext ctx{i18n::Language::EnUs};
  CHECK(check_dir(ctx, dir).is_ok());
  CHECK(!ctx.bag.has_errors());
}

TEST_CASE("A file checked alone reports one finding per problem") {
  // A match lowers into several instructions, one reading its scrutinee's
  // tag and one moving the payload out of it, and every one of them carries
  // the span of the whole expression. The place being gone is one problem
  // at that span, so a moved enum reads as one finding, and a file named on
  // its own reads the way a package does.
  constexpr std::string_view SOURCE =
      "enum E { A(String), B }\n\n"
      "fn take(e: E) -> i32 {\n  ret 1\n}\n\n"
      "fn main() -> i32 {\n"
      "  e := E::A(String::from(\"w\"))\n"
      "  _ := take(e)\n"
      "  m := match e {\n"
      "    E::A(s) => s,\n"
      "    E::B => String::from(\"n\"),\n"
      "  }\n"
      "  println(\"{}\", m)\n"
      "  ret 0\n}\n";

  PipelineContext ctx{i18n::Language::EnUs};
  CHECK(check_source(ctx, "main.al", SOURCE).is_err());
  u32 findings = 0;
  ctx.bag.for_each([&](const diag::Diagnostic& diagnostic) {
    findings += diagnostic.message.starts_with("Use of moved 'e'") ? 1 : 0;
  });
  CHECK(findings == 1);
}

TEST_CASE("Two statements that reach one moved place report twice") {
  // Collapsing the reads of one expression must not collapse the reads of
  // two, so the second match reports where it stands.
  constexpr std::string_view SOURCE =
      "enum E { A(String), B }\n\n"
      "fn take(e: E) -> i32 {\n  ret 1\n}\n\n"
      "fn main() -> i32 {\n"
      "  e := E::A(String::from(\"w\"))\n"
      "  _ := take(e)\n"
      "  a := match e {\n"
      "    E::A(s) => 1,\n"
      "    E::B => 2,\n"
      "  }\n"
      "  b := match e {\n"
      "    E::A(s) => 3,\n"
      "    E::B => 4,\n"
      "  }\n"
      "  ret a + b\n}\n";

  PipelineContext ctx{i18n::Language::EnUs};
  CHECK(check_source(ctx, "main.al", SOURCE).is_err());
  u32 findings = 0;
  ctx.bag.for_each([&](const diag::Diagnostic& diagnostic) {
    findings += diagnostic.message.starts_with("Use of moved 'e'") ? 1 : 0;
  });
  CHECK(findings == 2);
}

TEST_CASE("A suite source checked alone is the member it is") {
  // The target of a single-file check names the member it is when its path
  // ends at one the suite stages, so its module is the tree's root instead
  // of a root package holding a second copy of it. Two modules - the
  // fileless module above the leaf and the leaf - is what that reading
  // counts; a copy beside the staged one would count its own.
  for (const std::string_view member :
       {"core/string.al", "core/mem.al", "text/prelude.al"}) {
    CAPTURE(member);
    PipelineContext ctx{i18n::Language::EnUs};
    const StdSelection selection = full_std_selection();
    std::optional<std::string_view> bytes;
    for (const analyzer::ModuleInput& input : std_prelude(ctx, selection)) {
      if (input.name == member) {
        bytes = ctx.sources.bytes(input.id);
      }
    }
    CHECK(bytes.has_value());
    if (!bytes.has_value()) {
      continue;
    }
    const std::string name = "lib/std/" + std::string(member);
    const source::FileId root = ctx.sources.add_virtual(name, *bytes);
    base::Result<CheckOutcome, diag::Reported> outcome = check_root(ctx, root);
    CAPTURE(ctx.bag.error_count());
    CHECK(outcome.is_ok());
    if (outcome.is_ok()) {
      CHECK(std::move(outcome).unwrap().module_count == 2);
    }
  }
}

namespace {

constexpr std::string_view WHEN_MANIFEST =
    "[package]\nname = \"app\"\nversion = \"0.1.0\"\nlicense = \"\"\n\n"
    "[modules]\ninclude = [\"*\"]\n\n"
    "[[bin]]\npath = \"main.al\"\n";

constexpr std::string_view WHEN_MAIN =
    "#[when(target.os == \"linux\")]\nfn arm() -> i32 { ret 1 }\n"
    "#[when(target.os == \"windows\")]\nfn arm() -> i32 { ret 2 }\n"
    "fn main() -> i32 { ret arm() }\n";

base::Result<CheckOutcome, diag::Reported> check_when(PipelineContext& ctx,
                                                      std::string_view triple) {
  io::TempDir dir = io::TempDir::create_unique("alcy_check_when_test_");
  ctx.target = codegen::Target{std::string(triple), ir::PointerWidth::W64};
  if (!dir.write_file("proj/alcy.toml", WHEN_MANIFEST) ||
      !dir.write_file("proj/main.al", WHEN_MAIN)) {
    return base::make_err(diag::Reported{});
  }
  base::Result<path::Path, path::PathError> root =
      path::Path::from_native(dir.join("proj"));
  if (root.is_err()) {
    return base::make_err(diag::Reported{});
  }
  const path::Path root_path = std::move(root).unwrap();
  base::Result<source::FileId, source::SourceError> manifest =
      ctx.sources.load(root_path.join("alcy.toml").as_view());
  if (manifest.is_err()) {
    return base::make_err(diag::Reported{});
  }
  return check_package(ctx, root_path, std::move(manifest).unwrap(),
                       "alcy.toml");
}

}  // namespace

TEST_CASE("A false when gate removes the arm before resolution") {
  // Both arms define the same name; on either target exactly one is
  // present. Without the drop, both configurations would report a
  // duplicate definition on both OSes.
  PipelineContext linux_ctx{i18n::Language::EnUs};
  base::Result<CheckOutcome, diag::Reported> linux =
      check_when(linux_ctx, "x86_64-unknown-linux-gnu");
  CHECK(linux.is_ok());
  CHECK(!linux_ctx.bag.has_errors());

  PipelineContext windows_ctx{i18n::Language::EnUs};
  base::Result<CheckOutcome, diag::Reported> windows =
      check_when(windows_ctx, "x86_64-pc-windows-msvc");
  CHECK(windows.is_ok());
  CHECK(!windows_ctx.bag.has_errors());
}

TEST_CASE("No arms for a name leave the reference unresolved") {
  // A target matching neither arm finds no definition, and the
  // unresolved reference is the diagnostic the run reports.
  PipelineContext ctx{i18n::Language::EnUs};
  base::Result<CheckOutcome, diag::Reported> result =
      check_when(ctx, "x86_64-apple-darwin");
  CHECK(ctx.bag.has_errors());
  (void)result;
}

}  // namespace pipeline
