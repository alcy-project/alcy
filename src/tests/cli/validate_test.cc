// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "cli/validate.h"

#include <utility>

#include "cli/cli_config.h"
#include "diag/bag.h"
#include "diag/diagnostic.h"
#include "diag/origin.h"
#include "doctest/doctest.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/mem/arena.h"
#include "i18n/language.h"

namespace cli {

TEST_CASE("Config validation requires a subcommand") {
  const CliConfig config{};
  CHECK(validate_cli_config(config).is_err());
  CHECK(describe_config_error(ConfigError::MissingSubcommand,
                              i18n::Language::EnUs) == "No subcommand given");
}

TEST_CASE("Config validation rejects program arguments outside run") {
  CliConfig config{};
  config.subcommand = Subcommand::Check;
  config.program_args = {"extra"};
  CHECK(validate_cli_config(config).is_err());

  config.subcommand = Subcommand::Build;
  CHECK(validate_cli_config(config).is_err());
}

TEST_CASE("Config validation accepts run program arguments") {
  CliConfig config{};
  config.subcommand = Subcommand::Run;
  config.program_args = {"--flag", "value"};
  CHECK(validate_cli_config(config).is_ok());
}

TEST_CASE("Config validation accepts a plain command config") {
  CliConfig config{};
  config.subcommand = Subcommand::Init;
  CHECK(validate_cli_config(config).is_ok());
}

TEST_CASE("Config validation refuses release beside a profile") {
  CliConfig config{};
  config.subcommand = Subcommand::Build;
  config.profile = "fast";
  config.profile_given = true;
  config.release = true;
  CHECK(validate_cli_config(config).is_err());
  CHECK(describe_config_error(ConfigError::ReleaseWithProfile,
                              i18n::Language::EnUs) ==
        "`--release` is the same as `--profile release`; give one or the "
        "other");
}

TEST_CASE("Config validation splits files from packages") {
  CliConfig build{};
  build.subcommand = Subcommand::Build;
  build.input = "main.al";
  CHECK(validate_cli_config(build).is_err());

  CliConfig run{};
  run.subcommand = Subcommand::Run;
  run.input = "main.al";
  CHECK(validate_cli_config(run).is_err());

  CliConfig compile{};
  compile.subcommand = Subcommand::Compile;
  CHECK(validate_cli_config(compile).is_err());

  CliConfig both{};
  both.subcommand = Subcommand::Compile;
  both.stdin_source = true;
  both.input = "main.al";
  CHECK(validate_cli_config(both).is_err());

  CliConfig piped{};
  piped.subcommand = Subcommand::Compile;
  piped.stdin_source = true;
  CHECK(validate_cli_config(piped).is_err());

  CliConfig named{};
  named.subcommand = Subcommand::Compile;
  named.stdin_source = true;
  named.output = "main";
  CHECK(validate_cli_config(named).is_ok());

  // A module scope names modules of one manifest, so one root is what
  // it gets: a second directory is the contradiction the message
  // names, and one directory beside `--mod` is allowed.
  CliConfig check{};
  check.subcommand = Subcommand::Check;
  check.input = "pkg";
  check.mods = {"main"};
  CHECK(validate_cli_config(check).is_ok());

  CliConfig scoped{};
  scoped.subcommand = Subcommand::Check;
  scoped.input = "pkg-a";
  scoped.extra_roots = {"pkg-b"};
  scoped.mods = {"main"};
  CHECK(validate_cli_config(scoped).is_err());
  CHECK(
      describe_config_error(ConfigError::ModsWithInput, i18n::Language::EnUs) ==
      "`--mod` scopes one project; pass a single directory when "
      "naming modules");
}

TEST_CASE("Config validation refuses fmt --stdin beside a named file") {
  CliConfig both{};
  both.subcommand = Subcommand::Fmt;
  both.fmt_stdin = true;
  both.fmt_files = {"main.al"};
  CHECK(validate_cli_config(both).is_err());
  CHECK(describe_config_error(ConfigError::FmtStdinWithFiles,
                              i18n::Language::EnUs) ==
        "The `--stdin` flag takes no files");

  CliConfig piped{};
  piped.subcommand = Subcommand::Fmt;
  piped.fmt_stdin = true;
  CHECK(validate_cli_config(piped).is_ok());

  CliConfig named{};
  named.subcommand = Subcommand::Fmt;
  named.fmt_files = {"main.al"};
  CHECK(validate_cli_config(named).is_ok());

  // Naming no file leaves the pipe as the only source, which is what an
  // editor buffer relies on; it is not a configuration error.
  CliConfig bare{};
  bare.subcommand = Subcommand::Fmt;
  CHECK(validate_cli_config(bare).is_ok());
}

TEST_CASE("Every configuration error renders a message") {
  for (u8 i = 0; i <= static_cast<u8>(ConfigError::CleanCacheWithTarget); ++i) {
    CHECK(!describe_config_error(static_cast<ConfigError>(i),
                                 i18n::Language::EnUs)
               .empty());
  }
}

TEST_CASE("Config validation keeps the multi-root flags single-rooted") {
  CliConfig output{};
  output.subcommand = Subcommand::Build;
  output.input = "pkg-a";
  output.extra_roots = {"pkg-b"};
  output.output = "out/demo";
  CHECK(validate_cli_config(output).is_err());
  CHECK(describe_config_error(ConfigError::OutputWithMultipleRoots,
                              i18n::Language::EnUs) ==
        "`--output` names one artifact and cannot serve several roots");

  CliConfig built{};
  built.subcommand = Subcommand::Build;
  built.input = "pkg-a";
  built.extra_roots = {"pkg-b"};
  CHECK(validate_cli_config(built).is_ok());

  CliConfig manifest{};
  manifest.subcommand = Subcommand::Check;
  manifest.input = "pkg-a";
  manifest.extra_roots = {"pkg-b"};
  manifest.manifest = "other/alcy.toml";
  CHECK(validate_cli_config(manifest).is_err());
  CHECK(describe_config_error(ConfigError::ManifestWithMultipleRoots,
                              i18n::Language::EnUs) ==
        "`--manifest` names one manifest and cannot serve several roots");
}

TEST_CASE("Config error links conflicting profile flags") {
  mem::Arena arena;
  arena.reserve(1u << 20);
  diag::DiagBag bag{arena, i18n::Language::EnUs};
  CliConfig config;
  config.provenance.release.argument_index = 1;
  config.provenance.profile.argument_index = 2;
  const std::string_view args[] = {"alcy", "--release", "--profile", "fast"};
  append_config_error_diagnostic(bag, ConfigError::ReleaseWithProfile, config,
                                 args);
  const diag::Diagnostic* diagnostic = bag.at(0);
  CHECK(diagnostic != nullptr);
  if (diagnostic == nullptr) {
    return;
  }
  CHECK(diagnostic->has_primary);
  CHECK(diagnostic->primary.origin.storage.argument.argv_index == 2);
  CHECK(diagnostic->related_count == 1);
  CHECK(diagnostic->related[0].origin.storage.argument.argv_index == 1);
}

}  // namespace cli
