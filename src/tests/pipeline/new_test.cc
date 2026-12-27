// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pipeline/new.h"

#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "doctest/doctest.h"
#include "fpag/base/numeric.h"
#include "fpag/io/file_handle.h"
#include "fpag/io/io_util.h"
#include "fpag/io/temp_dir.h"
#include "i18n/language.h"
#include "pipeline/pipeline_context.h"
#include "pipeline/vcs.h"

namespace pipeline {

namespace {
PipelineContext& full_context() {
  static PipelineContext ctx{i18n::Language::EnUs};
  return ctx;
}
}  // namespace

PipelineContext& ctx_full = full_context();

TEST_CASE("Valid package names") {
  CHECK(valid_package_name("mypkg"));
  CHECK(valid_package_name("my-pkg_123"));
  CHECK(valid_package_name("A"));
}

TEST_CASE("Invalid package names") {
  CHECK(!valid_package_name(""));
  CHECK(!valid_package_name("my pkg"));
  CHECK(!valid_package_name("my/pkg"));
  CHECK(!valid_package_name("my.pkg"));
  CHECK(!valid_package_name("pkg!"));
}

TEST_CASE("Full scaffold keeps an existing .alcy file") {
  io::TempDir dir = io::TempDir::create_unique("alcy_full_full_keep_");
  CHECK(dir.make_dir("mine"));
  CHECK(dir.make_dir("mine/.alcy"));
  const std::string_view MINE = "# mine\n";
  CHECK(
      io::write_file(std::span<const u8>(
                         reinterpret_cast<const u8*>(MINE.data()), MINE.size()),
                     dir.join("mine/.alcy/lint.toml")));

  PipelineContext ctx{i18n::Language::EnUs};
  NewResult result =
      create_new_package(ctx, dir.join("mine"), Vcs::Git, /*full=*/true, "");
  CHECK(result.is_ok());
  if (result.is_ok()) {
    CHECK(std::move(result).unwrap().kept_config_files == 1);
  }
  CHECK(io::read_file(dir.join("mine/.alcy/lint.toml")) == "# mine\n");
  // The rest of the scaffold is still written.
  CHECK(io::read_file(dir.join("mine/.alcy/toolchain.toml")).size() > 0);
  CHECK(io::read_file(dir.join("mine/.alcy/profile.toml")).size() > 0);
}

TEST_CASE("Init derives the package name from the directory") {
  io::TempDir dir = io::TempDir::create_unique("alcy_init_name_test_");
  PipelineContext ctx{i18n::Language::EnUs};
  const std::string target = dir.join("myproj");
  CHECK(init_package(ctx, target, Vcs::Git).is_ok());
  io::FileHandle manifest;
  CHECK(manifest.open(dir.join("myproj/alcy.toml"), io::FileAccess::Read));
  io::FileHandle main;
  CHECK(main.open(dir.join("myproj/main.al"), io::FileAccess::Read));
  io::FileHandle gitignore;
  CHECK(gitignore.open(dir.join("myproj/.gitignore"), io::FileAccess::Read));
}

TEST_CASE("Init depends on the standard project by default") {
  io::TempDir dir = io::TempDir::create_unique("alcy_init_deps_test_");
  PipelineContext ctx{i18n::Language::EnUs};
  const std::string target = dir.join("myproj");
  CHECK(init_package(ctx, target, Vcs::Git).is_ok());
  // The default program prints, so the default manifest names the project
  // that provides it.
  const std::string text = io::read_file(dir.join("myproj/alcy.toml"));
  CHECK(text.find("\"alcy/std/*\"") != std::string::npos);
}

TEST_CASE("Init refuses to overwrite an existing package") {
  io::TempDir dir = io::TempDir::create_unique("alcy_init_overwrite_test_");
  PipelineContext ctx{i18n::Language::EnUs};
  const std::string target = dir.join("myproj");
  CHECK(init_package(ctx, target, Vcs::Git).is_ok());
  CHECK(init_package(ctx, target, Vcs::Git).is_err());
  CHECK(ctx.bag.has_errors());
}

TEST_CASE("Init without a VCS writes no ignore file") {
  io::TempDir dir = io::TempDir::create_unique("alcy_init_novcs_test_");
  PipelineContext ctx{i18n::Language::EnUs};
  const std::string target = dir.join("myproj");
  CHECK(init_package(ctx, target, Vcs::None).is_ok());
  io::FileHandle manifest;
  CHECK(manifest.open(dir.join("myproj/alcy.toml"), io::FileAccess::Read));
  io::FileHandle gitignore;
  CHECK(!gitignore.open(dir.join("myproj/.gitignore"), io::FileAccess::Read));
}

TEST_CASE("Init without a VCS leaves an existing ignore file alone") {
  io::TempDir dir = io::TempDir::create_unique("alcy_init_novcs_keep_test_");
  CHECK(dir.make_dir("mine"));
  const std::string_view MINE = "# mine\n";
  CHECK(
      io::write_file(std::span<const u8>(
                         reinterpret_cast<const u8*>(MINE.data()), MINE.size()),
                     dir.join("mine/.gitignore")));

  PipelineContext ctx{i18n::Language::EnUs};
  // The ignore file belongs to the user, so its presence is not a reason
  // to refuse: only the package files are Alcy's to write.
  CHECK(init_package(ctx, dir.join("mine"), Vcs::None).is_ok());
  CHECK(io::read_file(dir.join("mine/.gitignore")) == "# mine\n");
}

TEST_CASE("Init appends the output entry to an existing ignore file") {
  io::TempDir dir = io::TempDir::create_unique("alcy_init_ignore_append_");
  CHECK(dir.make_dir("mine"));
  const std::string_view MINE = "# mine\n*.log";
  CHECK(
      io::write_file(std::span<const u8>(
                         reinterpret_cast<const u8*>(MINE.data()), MINE.size()),
                     dir.join("mine/.gitignore")));

  PipelineContext ctx{i18n::Language::EnUs};
  NewResult result = init_package(ctx, dir.join("mine"), Vcs::Git);
  CHECK(result.is_ok());
  if (result.is_ok()) {
    CHECK(std::move(result).unwrap().ignore_file == IgnoreFile::Appended);
  }
  CHECK(io::read_file(dir.join("mine/.gitignore")) == "# mine\n*.log\n/out/\n");
}

TEST_CASE("Init leaves an ignore file that already ignores out alone") {
  io::TempDir dir = io::TempDir::create_unique("alcy_init_ignore_kept_");
  CHECK(dir.make_dir("mine"));
  const std::string_view MINE = "out/\n";
  CHECK(
      io::write_file(std::span<const u8>(
                         reinterpret_cast<const u8*>(MINE.data()), MINE.size()),
                     dir.join("mine/.gitignore")));

  PipelineContext ctx{i18n::Language::EnUs};
  NewResult result = init_package(ctx, dir.join("mine"), Vcs::Git);
  CHECK(result.is_ok());
  if (result.is_ok()) {
    CHECK(std::move(result).unwrap().ignore_file == IgnoreFile::AlreadyIgnored);
  }
  CHECK(io::read_file(dir.join("mine/.gitignore")) == "out/\n");
}

TEST_CASE("New with a path creates the directories it names") {
  io::TempDir dir = io::TempDir::create_unique("alcy_new_path_test_");
  PipelineContext ctx{i18n::Language::EnUs};
  NewResult result =
      create_new_package(ctx, dir.join("first-party/cli"), Vcs::None);
  CHECK(result.is_ok());
  if (result.is_ok()) {
    CHECK(std::move(result).unwrap().name == "cli");
  }
  const std::string manifest =
      io::read_file(dir.join("first-party/cli/alcy.toml"));
  CHECK(manifest.find("name = \"cli\"") != std::string::npos);
}

TEST_CASE("A new project writes its identity and ignores out") {
  io::TempDir dir = io::TempDir::create_unique("alcy_new_project_test_");
  PipelineContext ctx{i18n::Language::EnUs};
  NewResult result =
      create_new_project(ctx, dir.join("tools"), "acme/tools", Vcs::Git);
  CHECK(result.is_ok());
  if (result.is_ok()) {
    CHECK(std::move(result).unwrap().name == "tools");
  }
  const std::string manifest = io::read_file(dir.join("tools/alcy.toml"));
  CHECK(manifest.find("name = \"tools\"") != std::string::npos);
  CHECK(manifest.find("owner = \"acme\"") != std::string::npos);
  CHECK(manifest.find("packages = []") != std::string::npos);
  CHECK(io::read_file(dir.join("tools/.gitignore")) == "/out/\n");
}

TEST_CASE("A package created in a project joins it") {
  io::TempDir dir = io::TempDir::create_unique("alcy_project_member_test_");
  PipelineContext ctx{i18n::Language::EnUs};
  const std::string root = dir.join("tools");
  CHECK(create_new_project(ctx, root, "acme/tools", Vcs::Git).is_ok());

  NewResult first = create_new_package(ctx, dir.join("tools/cli"), Vcs::Git);
  CHECK(first.is_ok());
  if (first.is_ok()) {
    const TemplateResult created = std::move(first).unwrap();
    CHECK(created.name == "cli");
    CHECK(created.project == "acme/tools");
  }
  NewResult nested =
      create_new_package(ctx, dir.join("tools/first-party/other"), Vcs::None);
  CHECK(nested.is_ok());

  const std::string project_text = io::read_file(dir.join("tools/alcy.toml"));
  CHECK(project_text.find("packages = [\"cli\", \"first-party/other\"]") !=
        std::string::npos);
  const std::string member = io::read_file(dir.join("tools/cli/alcy.toml"));
  // A member takes the project's identity by spelling the inheritance;
  // nothing travels between manifests otherwise.
  CHECK(member.find("version.project = true") != std::string::npos);
  CHECK(member.find("license.project = true") != std::string::npos);
  // The project root owns the build output its members share, so the
  // member writes no ignore file.
  io::FileHandle ignore;
  CHECK(!ignore.open(dir.join("tools/cli/.gitignore"), io::FileAccess::Read));
}

TEST_CASE("A project refuses a member name it already holds") {
  io::TempDir dir = io::TempDir::create_unique("alcy_project_clash_test_");
  PipelineContext ctx{i18n::Language::EnUs};
  CHECK(create_new_project(ctx, dir.join("tools"), "tools", Vcs::None).is_ok());
  CHECK(create_new_package(ctx, dir.join("tools/cli"), Vcs::None).is_ok());
  // Another path with the same last segment would be addressed by the
  // same name, and the refusal comes before any file is written.
  CHECK(create_new_package(ctx, dir.join("tools/vendor/cli"), Vcs::None)
            .is_err());
  CHECK(ctx.bag.has_errors());
  io::FileHandle manifest;
  CHECK(!manifest.open(dir.join("tools/vendor/cli/alcy.toml"),
                       io::FileAccess::Read));
}

TEST_CASE("Full scaffold writes every key and the config files") {
  io::TempDir dir = io::TempDir::create_unique("alcy_full_scaffold_test_");
  const std::string target = dir.join("myproj");
  const std::string_view rules = "unused-variable = \"warn\"\n";
  CHECK(init_package(ctx_full, target, Vcs::None, true, rules).is_ok());
  const std::string manifest = io::read_file(dir.join("myproj/alcy.toml"));
  CHECK(manifest.find("owner = \"\"") != std::string::npos);
  CHECK(manifest.find("edition = \"\"") != std::string::npos);
  CHECK(manifest.find("name = \"myproj\"") != std::string::npos);
  CHECK(manifest.find("export = []") != std::string::npos);
  const std::string lint = io::read_file(dir.join("myproj/.alcy/lint.toml"));
  CHECK(lint.find(rules) != std::string::npos);
  io::FileHandle toolchain;
  CHECK(toolchain.open(dir.join("myproj/.alcy/toolchain.toml"),
                       io::FileAccess::Read));
  io::FileHandle profile;
  CHECK(profile.open(dir.join("myproj/.alcy/profile.toml"),
                     io::FileAccess::Read));
}

TEST_CASE("Init makes a project in an existing directory") {
  io::TempDir dir = io::TempDir::create_unique("alcy_init_project_test_");
  PipelineContext ctx{i18n::Language::EnUs};
  NewResult result =
      init_project(ctx, dir.join("tools"), "acme/tools", Vcs::Git, false, {});
  CHECK(result.is_ok());
  if (result.is_ok()) {
    const TemplateResult created = std::move(result).unwrap();
    CHECK(created.name == "tools");
    CHECK(created.project.empty());
  }
  const std::string manifest = io::read_file(dir.join("tools/alcy.toml"));
  CHECK(manifest.find("owner = \"acme\"") != std::string::npos);
  CHECK(manifest.find("name = \"tools\"") != std::string::npos);
  CHECK(io::read_file(dir.join("tools/.gitignore")) == "/out/\n");
  // A second init in the same directory refuses to overwrite it.
  CHECK(init_project(ctx, dir.join("tools"), "acme/tools", Vcs::Git, false, {})
            .is_err());
}

TEST_CASE("A full project writes its config files") {
  io::TempDir dir = io::TempDir::create_unique("alcy_full_project_test_");
  PipelineContext ctx{i18n::Language::EnUs};
  const std::string_view rules = "unused-variable = \"warn\"\n";
  CHECK(init_project(ctx, dir.join("tools"), "tools", Vcs::None, true, rules)
            .is_ok());
  const std::string lint = io::read_file(dir.join("tools/.alcy/lint.toml"));
  CHECK(lint.find(rules) != std::string::npos);
  io::FileHandle toolchain;
  CHECK(toolchain.open(dir.join("tools/.alcy/toolchain.toml"),
                       io::FileAccess::Read));
  io::FileHandle profile;
  CHECK(
      profile.open(dir.join("tools/.alcy/profile.toml"), io::FileAccess::Read));
}

TEST_CASE("A project name that is not owner and name is refused") {
  const std::string_view specs[] = {
      "/tools", "acme/tools/extra", "acme/", "bad owner/tools", "tools!", ""};
  for (const std::string_view spec : specs) {
    io::TempDir dir = io::TempDir::create_unique("alcy_project_spec_test_");
    PipelineContext ctx{i18n::Language::EnUs};
    CHECK(create_new_project(ctx, dir.join("out"), spec, Vcs::None).is_err());
    CHECK(ctx.bag.has_errors());
    io::FileHandle manifest;
    CHECK(!manifest.open(dir.join("out/alcy.toml"), io::FileAccess::Read));
  }
}

TEST_CASE("Init also refuses a project name that is not owner and name") {
  io::TempDir dir = io::TempDir::create_unique("alcy_init_project_bad_");
  PipelineContext ctx{i18n::Language::EnUs};
  CHECK(init_project(ctx, dir.join("tools"), "a/b/c", Vcs::Git, false, {})
            .is_err());
  CHECK(ctx.bag.has_errors());
}

TEST_CASE("A new package whose directory name is invalid is refused") {
  io::TempDir dir = io::TempDir::create_unique("alcy_new_badname_test_");
  PipelineContext ctx{i18n::Language::EnUs};
  CHECK(create_new_package(ctx, dir.join("bad.name"), Vcs::None).is_err());
  CHECK(ctx.bag.has_errors());
  io::FileHandle manifest;
  CHECK(!manifest.open(dir.join("bad.name/alcy.toml"), io::FileAccess::Read));
}

TEST_CASE("Creating the same package twice refuses the second") {
  io::TempDir dir = io::TempDir::create_unique("alcy_new_twice_test_");
  PipelineContext ctx{i18n::Language::EnUs};
  const std::string target = dir.join("proj");
  CHECK(create_new_package(ctx, target, Vcs::None).is_ok());
  CHECK(create_new_package(ctx, target, Vcs::None).is_err());
  CHECK(ctx.bag.has_errors());
}

TEST_CASE("A project refuses the member path it already lists") {
  io::TempDir dir = io::TempDir::create_unique("alcy_project_dup_test_");
  PipelineContext ctx{i18n::Language::EnUs};
  CHECK(create_new_project(ctx, dir.join("tools"), "tools", Vcs::None).is_ok());
  CHECK(create_new_package(ctx, dir.join("tools/cli"), Vcs::None).is_ok());
  CHECK(create_new_package(ctx, dir.join("tools/cli"), Vcs::None).is_err());
  CHECK(ctx.bag.has_errors());
}

TEST_CASE("A member joins a project whose list ends with a comma") {
  io::TempDir dir = io::TempDir::create_unique("alcy_project_comma_test_");
  CHECK(dir.write_file("tools/alcy.toml",
                       "[project]\n"
                       "name = \"tools\"\n"
                       "license = \"\"\n"
                       "owner = \"acme\"\n"
                       "packages = [\n"
                       "  \"cli\",\n"
                       "]\n"));
  CHECK(dir.write_file("tools/cli/alcy.toml",
                       "[package]\nname = \"cli\"\nversion = \"0.1.0\"\n"
                       "license = \"\"\n"));
  CHECK(
      dir.write_file("tools/cli/main.al", "fn main() -> i32 {\n  ret 0\n}\n"));

  PipelineContext ctx{i18n::Language::EnUs};
  CHECK(create_new_package(ctx, dir.join("tools/other"), Vcs::None).is_ok());
  const std::string project_text = io::read_file(dir.join("tools/alcy.toml"));
  // The new entry lands after the trailing comma, at its indent.
  CHECK(project_text.find("\"cli\",\n  \"other\",") != std::string::npos);
}

TEST_CASE("A member joins a project whose list is written on one line") {
  io::TempDir dir = io::TempDir::create_unique("alcy_project_comma1_test_");
  CHECK(dir.write_file("tools/alcy.toml",
                       "[project]\n"
                       "name = \"tools\"\n"
                       "license = \"\"\n"
                       "owner = \"acme\"\n"
                       "packages = [\"cli\", ]\n"));
  CHECK(dir.write_file("tools/cli/alcy.toml",
                       "[package]\nname = \"cli\"\nversion = \"0.1.0\"\n"
                       "license = \"\"\n"));
  CHECK(
      dir.write_file("tools/cli/main.al", "fn main() -> i32 {\n  ret 0\n}\n"));

  PipelineContext ctx{i18n::Language::EnUs};
  CHECK(create_new_package(ctx, dir.join("tools/other"), Vcs::None).is_ok());
  const std::string project_text = io::read_file(dir.join("tools/alcy.toml"));
  CHECK(project_text.find("[\"cli\", \"other\", ]") != std::string::npos);
}

TEST_CASE("A package under a broken project manifest is refused") {
  io::TempDir dir = io::TempDir::create_unique("alcy_broken_project_test_");
  // A project that names itself but grants no license does not parse as
  // a project, so there is nothing to join.
  CHECK(dir.write_file("tools/alcy.toml", "[project]\nname = \"tools\"\n"));
  PipelineContext ctx{i18n::Language::EnUs};
  CHECK(create_new_package(ctx, dir.join("tools/cli"), Vcs::None).is_err());
  CHECK(ctx.bag.has_errors());
  io::FileHandle manifest;
  CHECK(!manifest.open(dir.join("tools/cli/alcy.toml"), io::FileAccess::Read));
}

TEST_CASE("A full project member takes the project's config") {
  io::TempDir dir = io::TempDir::create_unique("alcy_full_member_test_");
  const std::string root = dir.join("tools");
  CHECK(create_new_project(ctx_full, root, "acme/tools", Vcs::None, true, {})
            .is_ok());
  CHECK(create_new_package(ctx_full, dir.join("tools/cli"), Vcs::None, true, {})
            .is_ok());
  const std::string member = io::read_file(dir.join("tools/cli/alcy.toml"));
  CHECK(member.find("owner.project = true") != std::string::npos);
  io::FileHandle config;
  CHECK(!config.open(dir.join("tools/cli/.alcy/toolchain.toml"),
                     io::FileAccess::Read));
}
}  // namespace pipeline

