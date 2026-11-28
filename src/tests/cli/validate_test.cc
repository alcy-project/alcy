// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "cli/validate.h"

#include <utility>

#include "cli/cli_config.h"
#include "doctest/doctest.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "i18n/language.h"
#include "pipeline/profiler.h"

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

  CliConfig check{};
  check.subcommand = Subcommand::Check;
  check.input = "pkg";
  check.file = "main.al";
  CHECK(validate_cli_config(check).is_err());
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

TEST_CASE("Config validation refuses a repeated profiler") {
  CliConfig config{};
  config.subcommand = Subcommand::Run;
  config.profilers = {pipeline::ProfilerKind::Cpu, pipeline::ProfilerKind::Cpu};
  base::Result<void, ConfigError> refused = validate_cli_config(config);
  CHECK(refused.is_err());
  if (refused.is_err()) {
    const ConfigError error = std::move(refused).unwrap_err();
    CHECK(error == ConfigError::DuplicateProfiler);
    CHECK(describe_config_error(error, i18n::Language::EnUs) ==
          "The same profiler cannot be named twice");
  }

  CliConfig both{};
  both.subcommand = Subcommand::Run;
  both.profilers = {pipeline::ProfilerKind::Cpu,
                    pipeline::ProfilerKind::Memory};
  CHECK(validate_cli_config(both).is_ok());
}

TEST_CASE("Config validation requires a positive memory sample rate") {
  CliConfig config{};
  config.subcommand = Subcommand::Run;
  config.profilers = {pipeline::ProfilerKind::Memory};
  config.memory_sample_rate = 0;
  base::Result<void, ConfigError> refused = validate_cli_config(config);
  CHECK(refused.is_err());
  if (refused.is_err()) {
    const ConfigError error = std::move(refused).unwrap_err();
    CHECK(error == ConfigError::MemorySampleRateInvalid);
    CHECK(describe_config_error(error, i18n::Language::EnUs) ==
          "`--memory-sample-rate` must be at least one");
  }
}

TEST_CASE("Config validation refuses a bundle directory without a profiler") {
  CliConfig config{};
  config.subcommand = Subcommand::Run;
  config.profile_out = "out/prof";
  CHECK(validate_cli_config(config).is_err());
  CHECK(describe_config_error(ConfigError::ProfileOutWithoutProfiler,
                              i18n::Language::EnUs) ==
        "`--profile-out` needs at least one `--profiler` value");
}

TEST_CASE("Every configuration error renders a message") {
  for (u8 i = 0; i <= static_cast<u8>(ConfigError::MemorySampleRateInvalid);
       ++i) {
    CHECK(!describe_config_error(static_cast<ConfigError>(i),
                                 i18n::Language::EnUs)
               .empty());
  }
}

}  // namespace cli
