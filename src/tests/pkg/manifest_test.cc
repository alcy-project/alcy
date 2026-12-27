// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pkg/manifest.h"

#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "diag/bag.h"
#include "diag/diagnostic.h"
#include "diag/origin.h"
#include "diag/span.h"
#include "diag/stage.h"
#include "doctest/doctest.h"
#include "fpag/base/result.h"
#include "fpag/mem/arena.h"
#include "i18n/language.h"
#include "pkg/version.h"
#include "pkg/version_req.h"
#include "source/source.h"
#include "tests/util/test_util.h"

namespace pkg {

namespace {

struct Fixture {
  mem::Arena arena;
  diag::DiagBag bag{arena, i18n::Language::EnUs};

  Fixture() { arena.reserve(1u << 20); }
};

base::Result<PackageManifest, diag::Reported> parse_with_modules(
    std::string_view bytes,
    std::string_view filename,
    source::FileId file,
    diag::DiagBag& bag,
    mem::Arena& arena) {
  std::string owned(bytes);
  if (owned.find("[package]") != std::string::npos &&
      owned.find("[modules]") == std::string::npos) {
    owned += "\n[modules]\ninclude = [\"*\"]\n";
  }
  return parse_manifest(owned, filename, file, bag, arena);
}
constexpr std::string_view VALID_MANIFEST =
    "[package]\n"
    "name = \"hello\"\n"
    "version = \"0.1.0\"\n"
    "license = \"\"\n"
    "edition = \"2026\"\n"
    "\n"
    "[dependencies]\n"
    "foo = { path = \"../foo\" }\n"
    "bar = { path = \"libs/bar\" }\n";

}  // namespace

TEST_CASE("Manifest rejects unknown package keys") {
  Fixture f;
  constexpr std::string_view BYTES =
      "[package]\n"
      "name = \"hello\"\n"
      "version = \"0.1.0\"\n"
      "license = \"\"\n"
      "frobnicator = 3\n";
  const base::Result<PackageManifest, diag::Reported> result =
      parse_manifest(BYTES, "alcy.toml", source::UNKNOWN_FILE, f.bag, f.arena);
  CHECK(result.is_err());
  CHECK(f.bag.has_errors());
}

TEST_CASE("Version parses strict X.Y.Z") {
  CHECK(parse_version("0.1.0").unwrap() == Version{0, 1, 0});
  CHECK(parse_version("12.34.56").unwrap() == Version{12, 34, 56});
  CHECK(parse_version("").unwrap_err() == VersionError::Empty);
  CHECK(parse_version("1").unwrap_err() == VersionError::BadFormat);
  CHECK(parse_version("1.2").unwrap_err() == VersionError::BadFormat);
  CHECK(parse_version("1.2.3.4").unwrap_err() == VersionError::BadFormat);
  CHECK(parse_version("1.2.").unwrap_err() == VersionError::BadFormat);
  CHECK(parse_version("a.b.c").unwrap_err() == VersionError::BadFormat);
  CHECK(parse_version("1.2.x").unwrap_err() == VersionError::BadFormat);
  CHECK(parse_version("1.0.0-alpha").unwrap_err() == VersionError::BadFormat);
}

TEST_CASE("Manifest parses a valid package") {
  Fixture f;
  base::Result<PackageManifest, diag::Reported> result = parse_with_modules(
      VALID_MANIFEST, "alcy.toml", source::UNKNOWN_FILE, f.bag, f.arena);
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  const PackageManifest manifest = std::move(result).unwrap();
  CHECK(manifest.name == "hello");
  CHECK(manifest.version == Version{0, 1, 0});
  CHECK(manifest.edition == "2026");
  CHECK(!f.bag.has_errors());
  CHECK(manifest.dependency_count == 2);
  if (manifest.dependency_count != 2) {
    return;
  }
  // toml++ tables iterate key-sorted, so dependency order is deterministic
  // but not manifest order.
  CHECK(manifest.dependencies[0].name == "bar");
  CHECK(manifest.dependencies[0].path == "libs/bar");
  CHECK(manifest.dependencies[1].name == "foo");
  CHECK(manifest.dependencies[1].path == "../foo");
}

TEST_CASE("Manifest without dependencies parses") {
  Fixture f;
  constexpr std::string_view BYTES =
      "[package]\nname = \"solo\"\nversion = \"2.0.0\"\nlicense = \"\"\n";
  base::Result<PackageManifest, diag::Reported> result = parse_with_modules(
      BYTES, "alcy.toml", source::UNKNOWN_FILE, f.bag, f.arena);
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  const PackageManifest manifest = std::move(result).unwrap();
  CHECK(manifest.name == "solo");
  CHECK(manifest.dependency_count == 0);
  CHECK(manifest.dependencies == nullptr);
  CHECK(manifest.edition.empty());
  CHECK(manifest.bin_count == 0);
  CHECK(manifest.bins == nullptr);
}

TEST_CASE("Manifest parses binary targets") {
  Fixture f;
  constexpr std::string_view BYTES =
      "[package]\nname = \"app\"\nversion = \"0.1.0\"\nlicense = \"\"\n"
      "\n"
      "[[bin]]\npath = \"main.al\"\n"
      "\n"
      "[[bin]]\nname = \"tool\"\npath = \"tool.al\"\n";
  base::Result<PackageManifest, diag::Reported> result = parse_with_modules(
      BYTES, "alcy.toml", source::UNKNOWN_FILE, f.bag, f.arena);
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  const PackageManifest manifest = std::move(result).unwrap();
  CHECK(!f.bag.has_errors());
  CHECK(manifest.bin_count == 2);
  if (manifest.bin_count != 2) {
    return;
  }
  CHECK(manifest.bins[0].name.empty());
  CHECK(manifest.bins[0].path == "main.al");
  CHECK(manifest.bins[1].name == "tool");
  CHECK(manifest.bins[1].path == "tool.al");
}

TEST_CASE("Manifest parses a library target") {
  Fixture f;
  constexpr std::string_view BYTES =
      "[package]\nname = \"hash\"\nversion = \"0.1.0\"\nlicense = \"\"\n"
      "\n"
      "[lib]\nname = \"hash\"\npath = \"lib.al\"\n";
  base::Result<PackageManifest, diag::Reported> result = parse_with_modules(
      BYTES, "alcy.toml", source::UNKNOWN_FILE, f.bag, f.arena);
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  const PackageManifest manifest = std::move(result).unwrap();
  CHECK(!f.bag.has_errors());
  CHECK(manifest.bin_count == 0);
  CHECK(manifest.lib != nullptr);
  if (manifest.lib == nullptr) {
    return;
  }
  CHECK(manifest.lib->name == "hash");
  CHECK(manifest.lib->path == "lib.al");
  CHECK(verify_manifest(manifest).is_ok());
}

TEST_CASE("Manifest library names default empty") {
  Fixture f;
  constexpr std::string_view BYTES =
      "[package]\nname = \"hash\"\nversion = \"0.1.0\"\nlicense = \"\"\n"
      "\n"
      "[lib]\npath = \"lib.al\"\n";
  base::Result<PackageManifest, diag::Reported> result = parse_with_modules(
      BYTES, "alcy.toml", source::UNKNOWN_FILE, f.bag, f.arena);
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  const PackageManifest manifest = std::move(result).unwrap();
  CHECK(!f.bag.has_errors());
  CHECK(manifest.lib != nullptr);
  if (manifest.lib == nullptr) {
    return;
  }
  CHECK(manifest.lib->name.empty());
  CHECK(manifest.lib->path == "lib.al");
  CHECK(verify_manifest(manifest).is_ok());
}

TEST_CASE("Manifest rejects library targets without paths") {
  Fixture f;
  constexpr std::string_view BYTES =
      "[package]\nname = \"hash\"\nversion = \"0.1.0\"\nlicense = \"\"\n"
      "\n"
      "[lib]\nname = \"hash\"\n";
  CHECK(parse_with_modules(BYTES, "alcy.toml", source::UNKNOWN_FILE, f.bag,
                           f.arena)
            .is_err());
  CHECK(f.bag.has_errors());
}

TEST_CASE("Manifest parses the [spec] project-only list") {
  Fixture f;
  constexpr std::string_view BYTES =
      "[package]\nname = \"core\"\nversion = \"0.1.0\"\nlicense = \"\"\n"
      "\n"
      "[spec]\nproject-only = [\"Index\", \"Eq\"]\n";
  base::Result<PackageManifest, diag::Reported> result = parse_with_modules(
      BYTES, "alcy.toml", source::UNKNOWN_FILE, f.bag, f.arena);
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  const PackageManifest manifest = std::move(result).unwrap();
  CHECK(!f.bag.has_errors());
  CHECK(manifest.project_only_count == 2);
  if (manifest.project_only_count != 2) {
    return;
  }
  CHECK(manifest.project_only[0] == "Index");
  CHECK(manifest.project_only[1] == "Eq");
  CHECK(verify_manifest(manifest).is_ok());
}

TEST_CASE("Manifest without a [spec] table seals nothing") {
  Fixture f;
  constexpr std::string_view BYTES =
      "[package]\nname = \"solo\"\nversion = \"2.0.0\"\nlicense = \"\"\n";
  base::Result<PackageManifest, diag::Reported> result = parse_with_modules(
      BYTES, "alcy.toml", source::UNKNOWN_FILE, f.bag, f.arena);
  CHECK(result.is_ok());
  if (result.is_ok()) {
    const PackageManifest manifest = std::move(result).unwrap();
    CHECK(manifest.project_only == nullptr);
    CHECK(manifest.project_only_count == 0);
  }
  // An empty table and an empty list are both the same as none at all.
  constexpr std::string_view EMPTY_TABLE =
      "[package]\nname = \"solo\"\nversion = \"2.0.0\"\nlicense = "
      "\"\"\n[spec]\n";
  constexpr std::string_view EMPTY_LIST =
      "[package]\nname = \"solo\"\nversion = \"2.0.0\"\nlicense = \"\"\n"
      "[spec]\nproject-only = []\n";
  for (const std::string_view table : {EMPTY_TABLE, EMPTY_LIST}) {
    base::Result<PackageManifest, diag::Reported> parsed = parse_with_modules(
        table, "alcy.toml", source::UNKNOWN_FILE, f.bag, f.arena);
    CHECK(parsed.is_ok());
    if (!parsed.is_ok()) {
      continue;
    }
    const PackageManifest manifest = std::move(parsed).unwrap();
    CHECK(manifest.project_only == nullptr);
    CHECK(manifest.project_only_count == 0);
  }
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Manifest rejects bad [spec] tables") {
  const std::string head =
      "[package]\nname = \"x\"\nversion = \"0.1.0\"\nlicense = \"\"\n";
  struct Case {
    std::string bytes;
    std::string_view message;
  };
  const Case cases[] = {
      {"spec = \"Index\"\n" + head,
       "Manifest `alcy.toml`: [spec] must be a table"},
      {head + "[spec]\nproject-only = \"Index\"\n",
       "Manifest `alcy.toml`: [spec] project-only must be a list of strings"},
      {head + "[spec]\nproject-only = [\"Index\", 3]\n",
       "Manifest `alcy.toml`: [spec] project-only must be a list of strings"},
      {head + "[spec]\nproject-only = [\"Index\", \"\"]\n",
       "Manifest `alcy.toml`: [spec] project-only must be a list of strings"},
      {head + "[spec]\nproject-only = [\"Index\", \"Index\"]\n",
       "Manifest `alcy.toml`: duplicate [spec] project-only entry `Index`"},
      {head + "[spec]\nimplement = \"Index\"\n",
       "Manifest `alcy.toml`: [spec] implement must be a list of strings"},
      {head + "[spec]\nimplement = [\"Index\", 3]\n",
       "Manifest `alcy.toml`: [spec] implement must be a list of strings"},
      {head + "[spec]\nimplement = [\"Index\", \"\"]\n",
       "Manifest `alcy.toml`: [spec] implement must be a list of strings"},
      {head + "[spec]\nimplement = [\"Index\", \"Index\"]\n",
       "Manifest `alcy.toml`: duplicate [spec] implement entry `Index`"},
      {head + "[spec]\nfrobnicate = []\n",
       "Manifest `alcy.toml`: unknown key in [spec]: `frobnicate`"},
  };
  for (const Case& test_case : cases) {
    Fixture f;
    base::Result<PackageManifest, diag::Reported> result = parse_with_modules(
        test_case.bytes, "alcy.toml", source::UNKNOWN_FILE, f.bag, f.arena);
    CHECK_MESSAGE(result.is_err(), test_case.bytes);
    CHECK(f.bag.has_errors());
    CHECK(f.bag.size() == 1);
    if (f.bag.size() != 1) {
      continue;
    }
    const diag::Diagnostic* const diag = f.bag.at(0);
    CHECK(diag != nullptr);
    if (diag == nullptr) {
      continue;
    }
    CHECK(diag->message == test_case.message);
  }
  // The implementing side parses into its own list beside the seal.
  Fixture f;
  constexpr std::string_view BYTES =
      "[package]\nname = \"x\"\nversion = \"0.1.0\"\nlicense = \"\"\n"
      "[spec]\nimplement = [\"PartialEq\", \"Index\"]\n";
  base::Result<PackageManifest, diag::Reported> result = parse_with_modules(
      BYTES, "alcy.toml", source::UNKNOWN_FILE, f.bag, f.arena);
  CHECK(result.is_ok());
  if (result.is_ok()) {
    const PackageManifest manifest = std::move(result).unwrap();
    CHECK(manifest.implement_count == 2);
    CHECK(manifest.implement != nullptr);
    if (manifest.implement_count == 2 && manifest.implement != nullptr) {
      CHECK(manifest.implement[0] == "PartialEq");
      CHECK(manifest.implement[1] == "Index");
    }
  }
}

TEST_CASE("Project manifest parses the std project") {
  Fixture f;
  // The [project] table of std/alcy.toml, comments aside: the parser
  // must accept the project the compiler embeds.
  constexpr std::string_view BYTES =
      "[project]\nname = \"std\"\nlicense = \"\"\nowner = \"alcy\"\n"
      "packages = [\"core\", \"fmt\", \"alloc\", \"collections\", \"atomic\", "
      "\"sync\", \"io\", \"network\", \"thread\", \"arch\", \"simd\", "
      "\"time\"]\n";
  base::Result<ProjectManifest, diag::Reported> result = parse_project_manifest(
      BYTES, "alcy.toml", source::UNKNOWN_FILE, f.bag, f.arena);
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  const ProjectManifest manifest = std::move(result).unwrap();
  CHECK(!f.bag.has_errors());
  CHECK(manifest.owner == "alcy");
  CHECK(manifest.name == "std");
  CHECK(manifest.package_count == 12);
  if (manifest.package_count != 12) {
    return;
  }
  CHECK(manifest.packages[0] == "core");
  CHECK(manifest.packages[2] == "alloc");
  CHECK(manifest.packages[3] == "collections");
  CHECK(manifest.packages[11] == "time");
  CHECK(verify_project_manifest(manifest).is_ok());

  // A fresh project has no members and no owner yet.
  constexpr std::string_view EMPTY =
      "[project]\nname = \"tools\"\nlicense = \"\"\npackages = []\n";
  base::Result<ProjectManifest, diag::Reported> empty_result =
      parse_project_manifest(EMPTY, "alcy.toml", source::UNKNOWN_FILE, f.bag,
                             f.arena);
  CHECK(empty_result.is_ok());
  if (empty_result.is_ok()) {
    CHECK(verify_project_manifest(std::move(empty_result).unwrap()).is_ok());
  }
}

TEST_CASE("A project's default run list is a subset of its packages") {
  constexpr std::string_view BASE =
      "[project]\nname = \"tools\"\nlicense = \"\"\n"
      "packages = [\"cli\", \"lib\"]\n";

  Fixture with_run;
  const std::string declared = std::string(BASE) + "default_run = [\"cli\"]\n";
  base::Result<ProjectManifest, diag::Reported> parsed =
      parse_project_manifest(declared, "alcy.toml", source::UNKNOWN_FILE,
                             with_run.bag, with_run.arena);
  CHECK(parsed.is_ok());
  if (parsed.is_ok()) {
    const ProjectManifest manifest = std::move(parsed).unwrap();
    CHECK(manifest.has_default_run);
    CHECK(manifest.default_run_count == 1);
    CHECK(manifest.default_run[0] == "cli");
    CHECK(verify_project_manifest(manifest).is_ok());
  }

  Fixture empty;
  const std::string empty_list = std::string(BASE) + "default_run = []\n";
  base::Result<ProjectManifest, diag::Reported> empty_parsed =
      parse_project_manifest(empty_list, "alcy.toml", source::UNKNOWN_FILE,
                             empty.bag, empty.arena);
  CHECK(empty_parsed.is_ok());
  if (empty_parsed.is_ok()) {
    const ProjectManifest manifest = std::move(empty_parsed).unwrap();
    CHECK(manifest.has_default_run);
    CHECK(manifest.default_run_count == 0);
    CHECK(verify_project_manifest(manifest).is_ok());
  }

  Fixture absent;
  base::Result<ProjectManifest, diag::Reported> absent_parsed =
      parse_project_manifest(BASE, "alcy.toml", source::UNKNOWN_FILE,
                             absent.bag, absent.arena);
  CHECK(absent_parsed.is_ok());
  if (absent_parsed.is_ok()) {
    CHECK(!std::move(absent_parsed).unwrap().has_default_run);
  }

  Fixture alien;
  const std::string not_a_member =
      std::string(BASE) + "default_run = [\"missing\"]\n";
  base::Result<ProjectManifest, diag::Reported> alien_parsed =
      parse_project_manifest(not_a_member, "alcy.toml", source::UNKNOWN_FILE,
                             alien.bag, alien.arena);
  CHECK(alien_parsed.is_ok());
  if (alien_parsed.is_ok()) {
    CHECK(verify_project_manifest(std::move(alien_parsed).unwrap()).is_err());
  }
}

TEST_CASE("Project manifest rejects the wrong kind and bad shapes") {
  Fixture f;
  constexpr std::string_view PACKAGE_MANIFEST =
      "[package]\nname = \"hash\"\nversion = \"0.1.0\"\nlicense = \"\"\n";
  CHECK(parse_project_manifest(PACKAGE_MANIFEST, "alcy.toml",
                               source::UNKNOWN_FILE, f.bag, f.arena)
            .is_err());
  constexpr std::string_view NO_SUITE = "[other]\n";
  CHECK(parse_project_manifest(NO_SUITE, "alcy.toml", source::UNKNOWN_FILE,
                               f.bag, f.arena)
            .is_err());
  constexpr std::string_view BAD_OWNER =
      "[project]\nowner = 1\nname = \"std\"\npackages = [\"core\"]\n";
  CHECK(parse_project_manifest(BAD_OWNER, "alcy.toml", source::UNKNOWN_FILE,
                               f.bag, f.arena)
            .is_err());
  constexpr std::string_view INHERITED_OWNER =
      "[project]\nowner.project = true\nname = \"std\"\n"
      "packages = [\"core\"]\n";
  CHECK(parse_project_manifest(INHERITED_OWNER, "alcy.toml",
                               source::UNKNOWN_FILE, f.bag, f.arena)
            .is_err());
  constexpr std::string_view BAD_VERSION =
      "[project]\nname = \"std\"\nlicense = \"\"\nversion = \"nope\"\n"
      "packages = [\"core\"]\n";
  CHECK(parse_project_manifest(BAD_VERSION, "alcy.toml", source::UNKNOWN_FILE,
                               f.bag, f.arena)
            .is_err());
  constexpr std::string_view NO_NAME =
      "[project]\nowner = \"alcy\"\npackages = [\"core\"]\n";
  CHECK(parse_project_manifest(NO_NAME, "alcy.toml", source::UNKNOWN_FILE,
                               f.bag, f.arena)
            .is_err());
  constexpr std::string_view NO_PACKAGES =
      "[project]\nowner = \"alcy\"\nname = \"std\"\nlicense = \"\"\n";
  CHECK(parse_project_manifest(NO_PACKAGES, "alcy.toml", source::UNKNOWN_FILE,
                               f.bag, f.arena)
            .is_err());
  constexpr std::string_view EMPTY_ENTRY =
      "[project]\nowner = \"alcy\"\nname = \"std\"\nlicense = \"\"\n"
      "packages = [\"\"]\n";
  CHECK(parse_project_manifest(EMPTY_ENTRY, "alcy.toml", source::UNKNOWN_FILE,
                               f.bag, f.arena)
            .is_err());
  constexpr std::string_view DUPLICATE =
      "[project]\nowner = \"alcy\"\nname = \"std\"\nlicense = \"\"\n"
      "packages = [\"core\", \"core\"]\n";
  CHECK(parse_project_manifest(DUPLICATE, "alcy.toml", source::UNKNOWN_FILE,
                               f.bag, f.arena)
            .is_err());
  CHECK(f.bag.has_errors());
}

TEST_CASE("Project manifest verification rejects bad shapes") {
  CHECK(verify_project_manifest(ProjectManifest{}).unwrap_err() ==
        ProjectError::EmptyName);
  // An owner-less, memberless project is a valid starting point.
  ProjectManifest fresh;
  fresh.name = "tools";
  CHECK(verify_project_manifest(fresh).is_ok());
  const std::string_view members[] = {"core", "core"};
  ProjectManifest duplicate;
  duplicate.name = "std";
  duplicate.packages = members;
  duplicate.package_count = 2;
  CHECK(verify_project_manifest(duplicate).unwrap_err() ==
        ProjectError::DuplicatePackageEntry);
  const std::string_view same_name[] = {"a/core", "b/core"};
  ProjectManifest names;
  names.name = "std";
  names.packages = same_name;
  names.package_count = 2;
  CHECK(verify_project_manifest(names).unwrap_err() ==
        ProjectError::DuplicatePackageName);
  const std::string_view trailing_slash[] = {"core/"};
  ProjectManifest bad_path;
  bad_path.name = "std";
  bad_path.packages = trailing_slash;
  bad_path.package_count = 1;
  CHECK(verify_project_manifest(bad_path).unwrap_err() ==
        ProjectError::BadPackageEntry);
  Fixture f;
  report_project_error(ProjectError::EmptyName, "alcy.toml", f.bag);
  CHECK(f.bag.has_errors());
}

TEST_CASE("Package manifest names a project manifest") {
  Fixture f;
  constexpr std::string_view BYTES =
      "[project]\nname = \"std\"\nlicense = \"\"\nowner = \"alcy\"\n"
      "packages = [\"core\"]\n";
  CHECK(parse_with_modules(BYTES, "alcy.toml", source::UNKNOWN_FILE, f.bag,
                           f.arena)
            .is_err());
  CHECK(f.bag.has_errors());
}

TEST_CASE("Manifest rejects binary targets without paths") {
  Fixture f;
  constexpr std::string_view BYTES =
      "[package]\nname = \"app\"\nversion = \"0.1.0\"\nlicense = \"\"\n"
      "\n"
      "[[bin]]\nname = \"tool\"\n";
  CHECK(parse_with_modules(BYTES, "alcy.toml", source::UNKNOWN_FILE, f.bag,
                           f.arena)
            .is_err());
  CHECK(f.bag.has_errors());
}

TEST_CASE("Manifest syntax errors carry spans") {
  Fixture f;
  constexpr std::string_view BYTES = "[package]\nname = \n";
  base::Result<PackageManifest, diag::Reported> result =
      parse_with_modules(BYTES, "alcy.toml", 3, f.bag, f.arena);
  CHECK(result.is_err());
  CHECK(f.bag.has_errors());
  CHECK(f.bag.size() == 1);
  if (f.bag.size() != 1) {
    return;
  }
  const diag::Diagnostic* const diag = f.bag.at(0);
  CHECK(diag != nullptr);
  if (diag == nullptr) {
    return;
  }
  CHECK(diag->severity == diag::Severity::Error);
  CHECK(diag->code.has_value());
  CHECK(diag->code.has_value());
  if (!diag->code.has_value()) {
    return;
  }
  CHECK(diag->code->stage == diag::Stage::Pkg);
  CHECK(diag->code->id == 1);
  const std::optional<diag::Span> primary = diag->primary_text_span();
  CHECK(primary.has_value());
  if (!primary.has_value()) {
    return;
  }
  CHECK(primary->file == 3);
}

// toml++ v3.4.0 called its key parser before checking the character that
// followed a table header's opening bracket; with `-fno-exceptions` that
// path asserts in debug and assumes the character is valid in release.
// The vendored fix rejects the byte first, so an unfinished header is a
// syntax error rather than a crash.
TEST_CASE("Manifest rejects an unfinished table header") {
  for (const std::string_view bytes : {"[\n", "[[\n", "[.\n", "[#\n"}) {
    Fixture f;
    base::Result<PackageManifest, diag::Reported> result =
        parse_with_modules(bytes, "alcy.toml", 3, f.bag, f.arena);
    CHECK(result.is_err());
    CHECK(f.bag.has_errors());
    CHECK(f.bag.size() == 1);
    if (f.bag.size() != 1) {
      continue;
    }
    const diag::Diagnostic* const diag = f.bag.at(0);
    CHECK(diag != nullptr);
    if (diag == nullptr) {
      continue;
    }
    CHECK(diag->severity == diag::Severity::Error);
    CHECK(diag->code.has_value());
    if (!diag->code.has_value()) {
      continue;
    }
    CHECK(diag->code->stage == diag::Stage::Pkg);
    CHECK(diag->code->id == 1);
    const std::optional<diag::Span> primary = diag->primary_text_span();
    CHECK(primary.has_value());
    if (!primary.has_value()) {
      continue;
    }
    CHECK(primary->file == 3);
  }
}

TEST_CASE("Manifest semantic errors are diagnosed") {
  Fixture f;
  constexpr std::string_view NO_PACKAGE = "[other]\n";
  CHECK(parse_with_modules(NO_PACKAGE, "alcy.toml", source::UNKNOWN_FILE, f.bag,
                           f.arena)
            .is_err());
  constexpr std::string_view NO_VERSION = "[package]\nname = \"x\"\n";
  CHECK(parse_with_modules(NO_VERSION, "alcy.toml", source::UNKNOWN_FILE, f.bag,
                           f.arena)
            .is_err());
  constexpr std::string_view BAD_VERSION =
      "[package]\nname = \"x\"\nversion = \"nope\"\nlicense = \"\"\n";
  CHECK(parse_version("nope").is_err());
  CHECK(parse_with_modules(BAD_VERSION, "alcy.toml", source::UNKNOWN_FILE,
                           f.bag, f.arena)
            .is_err());
  constexpr std::string_view REGISTRY_DEP =
      "[package]\nname = \"x\"\nversion = \"0.1.0\"\nlicense = \"\"\n"
      "[dependencies]\nfoo = \"1.0\"\n";
  CHECK(parse_with_modules(REGISTRY_DEP, "alcy.toml", source::UNKNOWN_FILE,
                           f.bag, f.arena)
            .is_err());
  constexpr std::string_view BAD_REQ =
      "[package]\nname = \"x\"\nversion = \"0.1.0\"\nlicense = \"\"\n"
      "[dependencies]\nfoo = { version = \"1.2\" }\n";
  CHECK(parse_with_modules(BAD_REQ, "alcy.toml", source::UNKNOWN_FILE, f.bag,
                           f.arena)
            .is_err());
  CHECK(f.bag.error_count() == 5);
}

namespace {

PackageManifest parse_ok(std::string_view bytes, Fixture& f) {
  base::Result<PackageManifest, diag::Reported> result = parse_with_modules(
      bytes, "alcy.toml", source::UNKNOWN_FILE, f.bag, f.arena);
  CHECK(result.is_ok());
  CHECK(!f.bag.has_errors());
  if (result.is_err()) {
    return PackageManifest{};
  }
  return std::move(result).unwrap();
}

ProjectManifest parse_project_ok(std::string_view bytes, Fixture& f) {
  base::Result<ProjectManifest, diag::Reported> result = parse_project_manifest(
      bytes, "alcy.toml", source::UNKNOWN_FILE, f.bag, f.arena);
  CHECK(result.is_ok());
  CHECK(!f.bag.has_errors());
  if (result.is_err()) {
    return ProjectManifest{};
  }
  return std::move(result).unwrap();
}

constexpr std::string_view DEPS_HEAD =
    "[package]\nname = \"x\"\nversion = \"0.1.0\"\nlicense = "
    "\"\"\n[dependencies]\n";

}  // namespace

TEST_CASE("Manifest parses project and package specifiers") {
  Fixture f;
  constexpr std::string_view BYTES =
      "[package]\nname = \"x\"\nversion = \"0.1.0\"\nlicense = "
      "\"\"\n[dependencies]\n"
      "\"alcy/std/*\" = {}\n"
      "\"alcy/std/core\" = {}\n";
  const PackageManifest manifest = parse_ok(BYTES, f);
  CHECK(manifest.dependency_count == 2);
  if (manifest.dependency_count != 2) {
    return;
  }
  // toml++ tables iterate key-sorted, so the glob (`*` sorts before
  // letters) comes first.
  const Dependency& glob = manifest.dependencies[0];
  CHECK(glob.spec == "alcy/std/*");
  CHECK(glob.owner == "alcy");
  CHECK(glob.project == "std");
  CHECK(glob.project_glob);
  CHECK(glob.member.empty());
  CHECK(glob.source == DependencySource::Unspecified);
  const Dependency& member = manifest.dependencies[1];
  CHECK(member.spec == "alcy/std/core");
  CHECK(member.member == "core");
  CHECK(!member.project_glob);
}

TEST_CASE("Manifest parses registry and git sources") {
  Fixture f;
  constexpr std::string_view BYTES =
      "[package]\nname = \"x\"\nversion = \"0.1.0\"\nlicense = "
      "\"\"\n[dependencies]\n"
      "\"acme/json\" = { version = \"1.x\" }\n"
      "\"acme/exact\" = { version = \"=2.3.4\" }\n"
      "\"acme/tool\" = { git = \"https://example.com/t.git\", "
      "path = \"pkg/tool\" }\n"
      "\"acme/pinned\" = { git = \"https://example.com/p.git\", "
      "tag = \"v0.9.0\" }\n"
      "\"acme/local\" = { path = \"../local\" }\n";
  const PackageManifest manifest = parse_ok(BYTES, f);
  CHECK(manifest.dependency_count == 5);
  if (manifest.dependency_count != 5) {
    return;
  }
  // Key-sorted: exact, json, local, pinned, tool.
  CHECK(manifest.dependencies[0].source == DependencySource::Registry);
  CHECK(manifest.dependencies[0].version == "=2.3.4");
  CHECK(manifest.dependencies[0].version_req.count == 1);
  CHECK(manifest.dependencies[0].version_req.bounds[0].op == VersionOp::Equal);
  CHECK(manifest.dependencies[0].version_req.bounds[0].version ==
        Version{2, 3, 4});
  CHECK(manifest.dependencies[1].version == "1.x");
  // A wildcard reaches the parser as the two bounds it stands for.
  CHECK(manifest.dependencies[1].version_req.count == 2);
  CHECK(manifest.dependencies[1].version_req.bounds[0].op ==
        VersionOp::GreaterEqual);
  CHECK(manifest.dependencies[1].version_req.bounds[0].version ==
        Version{1, 0, 0});
  CHECK(manifest.dependencies[1].version_req.bounds[1].op == VersionOp::Less);
  CHECK(manifest.dependencies[1].version_req.bounds[1].version ==
        Version{2, 0, 0});
  CHECK(manifest.dependencies[1].registry.empty());
  CHECK(manifest.dependencies[2].source == DependencySource::Path);
  CHECK(manifest.dependencies[2].path == "../local");
  CHECK(manifest.dependencies[3].source == DependencySource::Git);
  CHECK(manifest.dependencies[3].git_ref_kind == "tag");
  CHECK(manifest.dependencies[3].git_ref == "v0.9.0");
  CHECK(manifest.dependencies[4].source == DependencySource::Git);
  CHECK(manifest.dependencies[4].path == "pkg/tool");
  CHECK(manifest.dependencies[4].git_ref_kind.empty());
}

TEST_CASE("Manifest parses --deps fragments like manifest entries") {
  Fixture f;
  base::Result<Dependency, diag::Reported> bare =
      parse_dependency_flag(f.bag, f.arena, "alcy/std/*");
  CHECK(bare.is_ok());
  if (bare.is_ok()) {
    CHECK(std::move(bare).unwrap().project_glob);
  }
  base::Result<Dependency, diag::Reported> valued = parse_dependency_flag(
      f.bag, f.arena, "acme/json = { version = \"1.x\" }");
  CHECK(valued.is_ok());
  if (valued.is_ok()) {
    const Dependency dep = std::move(valued).unwrap();
    CHECK(dep.owner == "acme");
    CHECK(dep.source == DependencySource::Registry);
    CHECK(dep.version == "1.x");
    CHECK(dep.version_req.count == 2);
  }
  base::Result<Dependency, diag::Reported> aliased =
      parse_dependency_flag(f.bag, f.arena, "alcy/std/* = { as = \"stdlib\" }");
  CHECK(aliased.is_ok());
  if (aliased.is_ok()) {
    const Dependency dep = std::move(aliased).unwrap();
    CHECK(dep.project == "std");
    CHECK(dep.project_glob);
    CHECK(dep.as == "stdlib");
  }
  CHECK(parse_dependency_flag(f.bag, f.arena, "acme/x = { as = 1 }").is_err());
  CHECK(parse_dependency_flag(f.bag, f.arena, "acme/x = { frobnicate = 1 }")
            .is_err());
  CHECK(parse_dependency_flag(f.bag, f.arena, "acme/x = ").is_err());
  CHECK(f.bag.has_errors());
}

TEST_CASE("Manifest rejects malformed specifiers and sources") {
  struct Case {
    std::string_view entry;
  };
  const Case cases[] = {
      {"\"a/b/c/d\" = {}\n"},
      {"\"a//b\" = {}\n"},
      {"\"a/*/b\" = {}\n"},
      {"\"*\" = {}\n"},
      {"\"acme/x\" = { version = \"1.x\", git = \"https://e.com/r.git\" }\n"},
      {"\"acme/x\" = { version = \"1.x\", path = \"../x\" }\n"},
      {"\"acme/x\" = { version = \"^1.2.3\" }\n"},
      {"\"acme/x\" = { version = \"1.2.3.4\" }\n"},
      {"\"acme/x\" = { branch = \"main\" }\n"},
      {"\"acme/x\" = { git = \"https://e.com/r.git\", branch = \"a\", "
       "tag = \"b\" }\n"},
      {"\"acme/x\" = { frobnicate = \"yes\" }\n"},
      {"\"acme/x\" = \"1.0\"\n"},
  };
  for (const Case& c : cases) {
    Fixture f;
    std::string bytes(DEPS_HEAD);
    bytes += c.entry;
    CHECK(parse_with_modules(bytes, "alcy.toml", source::UNKNOWN_FILE, f.bag,
                             f.arena)
              .is_err());
  }
}

// The `[modules]` table. Parsing it is this module's - deciding which
// files an entry selects is the pipeline's, and is tested there.
constexpr std::string_view MODULES_MANIFEST =
    "[package]\n"
    "name = \"demo\"\n"
    "version = \"0.1.0\"\n"
    "license = \"\"\n"
    "\n"
    "[[bin]]\n"
    "name = \"demo\"\n"
    "path = \"main.al\"\n";

TEST_CASE("Manifest parses explicit module sets") {
  Fixture f;
  base::Result<PackageManifest, diag::Reported> result =
      parse_with_modules(std::string(MODULES_MANIFEST) +
                             "\n[modules]\n"
                             "include = [\"main\", \"utils/io\"]\n"
                             "export = [\"api\"]\n",
                         "alcy.toml", source::UNKNOWN_FILE, f.bag, f.arena);
  CHECK(result.is_ok());
  if (result.is_err()) {
    return;
  }
  const PackageManifest manifest = std::move(result).unwrap();
  CHECK(!manifest.modules.wildcard);
  CHECK(manifest.modules.include_count == 2);
  if (manifest.modules.include_count == 2) {
    CHECK(manifest.modules.include[0] == "main");
    CHECK(manifest.modules.include[1] == "utils/io");
  }
  CHECK(manifest.modules.export_count == 1);
  if (manifest.modules.export_count == 1) {
    CHECK(manifest.modules.exports[0] == "api");
  }
}

TEST_CASE("Manifest without modules selects wildcards") {
  Fixture f;
  base::Result<PackageManifest, diag::Reported> result = parse_with_modules(
      MODULES_MANIFEST, "alcy.toml", source::UNKNOWN_FILE, f.bag, f.arena);
  CHECK(result.is_ok());
  if (result.is_err()) {
    return;
  }
  const PackageManifest manifest = std::move(result).unwrap();
  CHECK(manifest.modules.wildcard);
  CHECK(manifest.modules.include_count == 0);
  CHECK(manifest.modules.export_count == 0);
}

TEST_CASE("Manifest rejects duplicate module entries") {
  Fixture f;
  base::Result<PackageManifest, diag::Reported> result =
      parse_with_modules(std::string(MODULES_MANIFEST) +
                             "\n[modules]\n"
                             "include = [\"main\", \"main\"]\n",
                         "alcy.toml", source::UNKNOWN_FILE, f.bag, f.arena);
  CHECK(result.is_err());
  CHECK(f.bag.has_errors());
}

TEST_CASE("Package identity parses literals and project markers") {
  Fixture f;
  constexpr std::string_view BYTES =
      "[package]\nname = \"cli\"\nversion.project = true\n"
      "owner.project = true\nlicense = \"MIT\"\n";
  const PackageManifest manifest = parse_ok(BYTES, f);
  CHECK(manifest.name == "cli");
  CHECK(!manifest.has_version);
  CHECK(manifest.version_from_project);
  CHECK(manifest.owner_from_project);
  CHECK(!manifest.license_from_project);
  CHECK(manifest.license == "MIT");
  // Only resolution turns a marker into a value, so an unresolved
  // manifest does not cross the verifier.
  CHECK(verify_manifest(manifest).unwrap_err() ==
        ManifestError::UnresolvedInheritance);
}

TEST_CASE("A member takes the keys it spelled from its project") {
  Fixture f;
  PackageManifest member = parse_ok(
      "[package]\nname = \"cli\"\nversion.project = true\n"
      "owner.project = true\nlicense.project = true\n",
      f);
  const ProjectManifest project = parse_project_ok(
      "[project]\nname = \"tools\"\nowner = \"acme\"\n"
      "version = \"1.2.3\"\nlicense = \"Apache-2.0\"\n"
      "packages = [\"cli\"]\n",
      f);
  CHECK(inherit_from_project(member, project).is_ok());
  CHECK(member.has_version);
  CHECK(member.version == Version{1, 2, 3});
  CHECK(member.owner == "acme");
  CHECK(member.license == "Apache-2.0");
  CHECK(verify_manifest(member).is_ok());
}

TEST_CASE("An inherited version needs a project that declares one") {
  Fixture f;
  PackageManifest member = parse_ok(
      "[package]\nname = \"cli\"\nversion.project = true\n"
      "license = \"\"\n",
      f);
  const ProjectManifest project = parse_project_ok(
      "[project]\nname = \"tools\"\nlicense = \"\"\npackages = []\n", f);
  CHECK(inherit_from_project(member, project).unwrap_err() ==
        InheritError::ProjectVersionMissing);
}

TEST_CASE("Identity fields refuse shapes that are not a value or a marker") {
  for (const std::string_view bytes :
       {"[package]\nname = \"x\"\nversion.project = false\n",
        "[package]\nname = \"x\"\nversion = \"0.1.0\"\nlicense = \"\"\n"
        "owner = { project = true, extra = 1 }\n",
        "[package]\nname = \"x\"\nversion = \"0.1.0\"\nlicense = 1\n"}) {
    Fixture f;
    CHECK(parse_with_modules(bytes, "alcy.toml", source::UNKNOWN_FILE, f.bag,
                             f.arena)
              .is_err());
    CHECK(f.bag.has_errors());
  }
}

TEST_CASE("Manifest warns about a pre-1.0 version range") {
  // The rule reads the parsed requirement, not the spelling: one
  // `Equal` bound is a pin and cannot drift, and every other
  // requirement that admits a pre-1.0 version warns.
  const auto warnings_for = [](std::string_view version) {
    Fixture f;
    std::string manifest =
        "[package]\n"
        "name = \"hello\"\n"
        "version = \"1.0.0\"\n"
        "license = \"\"\n"
        "\n"
        "[dependencies]\n"
        "\"hash/one\" = { version = \"";
    manifest += version;
    manifest += "\" }\n";
    base::Result<PackageManifest, diag::Reported> result = parse_with_modules(
        manifest, "alcy.toml", source::UNKNOWN_FILE, f.bag, f.arena);
    CHECK(result.is_ok());
    CHECK(!f.bag.has_errors());
    return f.bag.warning_count();
  };
  // A range admits a minor, and a minor may break before 1.0.
  CHECK(warnings_for("0.5.x") == 1);
  CHECK(warnings_for(">=0.5.0, <1.0.0") == 1);
  CHECK(warnings_for(" 0.5.x") == 1);
  // An exact pin cannot drift, whatever it was written as.
  CHECK(warnings_for("0.5.0") == 0);
  CHECK(warnings_for("=0.5.0") == 0);
  // A range that starts at 1.0 is not pre-minor at all.
  CHECK(warnings_for("1.2.x") == 0);
}

TEST_CASE("Manifest unknown keys point at the key") {
  Fixture f;
  constexpr std::string_view BYTES =
      "[package]\nname = \"app\"\nversion = \"0.1.0\"\nlicense = \"\"\n"
      "frobnicator = 3\n";
  CHECK(parse_with_modules(BYTES, "alcy.toml", 3, f.bag, f.arena).is_err());
  const diag::Diagnostic* const diagnostic = f.bag.at(0);
  CHECK(diagnostic != nullptr);
  if (diagnostic == nullptr) {
    return;
  }
  const std::optional<diag::Span> primary = diagnostic->primary_text_span();
  CHECK(primary.has_value());
  if (!primary.has_value()) {
    return;
  }
  CHECK(primary->offset == BYTES.find("frobnicator"));
  CHECK(primary->length == std::string_view("frobnicator").size());
}

TEST_CASE("Manifest unknown keys suggest the closest known spelling") {
  Fixture f;
  constexpr std::string_view BYTES =
      "[package]\nname = \"app\"\nversion = \"0.1.0\"\nlicense = \"\"\n"
      "versoin = \"0.2.0\"\n";
  CHECK(
      parse_with_modules(BYTES, "alcy.toml", source::FileId{1}, f.bag, f.arena)
          .is_err());
  CHECK(tests::has_suggestion(
      f.bag, "Manifest `alcy.toml`: unknown key `versoin`",
      "did you mean `version`?", "version",
      diag::Span{source::FileId{1}, static_cast<u32>(BYTES.find("versoin")),
                 7}));
}

TEST_CASE("Manifest unknown target triple suggests the closest known triple") {
  Fixture f;
  constexpr std::string_view BYTES =
      "[package]\nname = \"app\"\nversion = \"0.1.0\"\nlicense = \"\"\n"
      "targets = [\"x86_64-unknown-linux-gmu\"]\n";
  CHECK(
      parse_with_modules(BYTES, "alcy.toml", source::FileId{1}, f.bag, f.arena)
          .is_err());
  bool checked = false;
  f.bag.for_each([&](const diag::Diagnostic& d) {
    if (d.message.starts_with("Manifest `alcy.toml`: [package] targets: entry "
                              "'x86_64-unknown-linux-gmu'") &&
        d.suggestion_count == 1 && d.suggestions[0].edit_count == 1) {
      const diag::TextEdit& edit = d.suggestions[0].edits[0];
      CHECK(d.suggestions[0].message ==
            "did you mean `x86_64-unknown-linux-gnu`?");
      CHECK(edit.replacement == "x86_64-unknown-linux-gnu");
      CHECK(edit.span.offset == BYTES.find("x86_64-unknown-linux-gmu"));
      CHECK(edit.span.length ==
            std::string_view("x86_64-unknown-linux-gmu").size());
      checked = true;
    }
  });
  CHECK(checked);
}

TEST_CASE("Manifest invalid version names the value and the form") {
  Fixture f;
  constexpr std::string_view BYTES =
      "[package]\nname = \"app\"\nversion = \"1.0\"\nlicense = \"\"\n";
  CHECK(
      parse_with_modules(BYTES, "alcy.toml", source::FileId{1}, f.bag, f.arena)
          .is_err());
  CHECK(tests::has_message(
      f.bag,
      "Manifest `alcy.toml`: invalid [package] version '1.0'; the "
      "form is MAJOR.MINOR.PATCH, like 1.2.3"));
}

TEST_CASE("Manifest missing names point at the package table") {
  Fixture f;
  constexpr std::string_view BYTES =
      "[package]\nversion = \"0.1.0\"\nlicense = \"\"\n";
  CHECK(parse_with_modules(BYTES, "alcy.toml", 3, f.bag, f.arena).is_err());
  const diag::Diagnostic* const diagnostic = f.bag.at(0);
  CHECK(diagnostic != nullptr);
  if (diagnostic == nullptr) {
    return;
  }
  const std::optional<diag::Span> primary = diagnostic->primary_text_span();
  CHECK(primary.has_value());
  if (!primary.has_value()) {
    return;
  }
  CHECK(primary->offset == 0);
  CHECK(primary->length == std::string_view("[package]").size());
}

TEST_CASE("Manifest keeps declaration origins for later stages") {
  constexpr std::string_view BYTES =
      "[package]\n"
      "name = \"app\"\n"
      "version = \"0.1.0\"\n"
      "license = \"\"\n"
      "targets = [\"x86_64-unknown-linux-gnu\"]\n"
      "\n"
      "[dependencies]\n"
      "foo = { path = \"../foo\" }\n"
      "\n"
      "[[bin]]\n"
      "name = \"app\"\n"
      "path = \"main.al\"\n"
      "\n"
      "[modules]\n"
      "include = [\"main\", \"util\"]\n";
  const auto text_span = [](const std::optional<diag::Origin>& origin,
                            diag::Span& out) {
    if (!origin.has_value() || origin->kind != diag::OriginKind::Text) {
      return false;
    }
    out = {.file = origin->storage.text.file,
           .offset = origin->storage.text.offset,
           .length = origin->storage.text.length};
    return origin->storage.text.has_range;
  };
  Fixture f;
  base::Result<PackageManifest, diag::Reported> result =
      parse_manifest(BYTES, "alcy.toml", 3, f.bag, f.arena);
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  const PackageManifest manifest = std::move(result).unwrap();
  diag::Span span{};
  CHECK(text_span(manifest.name_origin, span));
  CHECK(span.file == 3);
  CHECK(span.offset == BYTES.find("\"app\""));
  CHECK(manifest.document.has_value());
  if (manifest.document.has_value()) {
    CHECK(manifest.document->storage.text.file == 3);
    CHECK(!manifest.document->storage.text.has_range);
  }
  CHECK(manifest.dependency_count == 1);
  if (manifest.dependency_count == 1) {
    CHECK(text_span(manifest.dependencies[0].origin, span));
    CHECK(span.offset == BYTES.find("{ path = \"../foo\" }"));
    CHECK(span.length == std::string_view("{ path = \"../foo\" }").size());
  }
  CHECK(manifest.bin_count == 1);
  if (manifest.bin_count == 1) {
    CHECK(text_span(manifest.bins[0].origin, span));
    CHECK(span.offset <= BYTES.find("main.al"));
    CHECK(span.offset + span.length >= BYTES.find("main.al") + 7);
  }
  CHECK(manifest.target_count == 1);
  CHECK(manifest.target_origins != nullptr);
  if (manifest.target_count == 1 && manifest.target_origins != nullptr) {
    const diag::Origin origin = manifest.target_origins[0];
    CHECK(text_span(origin, span));
    CHECK(span.offset == BYTES.find("\"x86_64-unknown-linux-gnu\""));
  }
  CHECK(manifest.modules.include_count == 2);
  CHECK(manifest.modules.include_origins != nullptr);
  if (manifest.modules.include_count == 2 &&
      manifest.modules.include_origins != nullptr) {
    const diag::Origin origin = manifest.modules.include_origins[1];
    CHECK(text_span(origin, span));
    CHECK(span.offset == BYTES.find("\"util\""));
  }
  // Without a file id there is nothing honest to point at.
  Fixture unlocated;
  base::Result<PackageManifest, diag::Reported> anonymous = parse_manifest(
      BYTES, "alcy.toml", source::UNKNOWN_FILE, unlocated.bag, unlocated.arena);
  CHECK(anonymous.is_ok());
  if (anonymous.is_ok()) {
    const PackageManifest unlocated_manifest = std::move(anonymous).unwrap();
    CHECK(!unlocated_manifest.name_origin.has_value());
    CHECK(!unlocated_manifest.document.has_value());
    CHECK(unlocated_manifest.dependency_count == 1);
    if (unlocated_manifest.dependency_count == 1) {
      CHECK(!unlocated_manifest.dependencies[0].origin.has_value());
    }
    CHECK(unlocated_manifest.modules.include_origins == nullptr);
  }
}

}  // namespace pkg
