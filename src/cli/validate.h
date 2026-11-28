// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <string>

#include "cli/cli_config.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "i18n/language.h"

namespace cli {

// Semantic failure of a parsed config, distinct from grammar failures:
// parse_args never produces these; they are combinations of otherwise
// valid fields that make no sense to dispatch.
enum class ConfigError : u8 {
  // Nothing to dispatch: no subcommand was selected.
  MissingSubcommand,
  // Trailing program arguments are only meaningful for `run`.
  UnexpectedProgramArgs,
  // `build` takes a package directory; a single file is `compile`'s.
  BuildSingleFile,
  // `run` takes a package directory; a single file is `compile`'s.
  RunSingleFile,
  // `test` takes a package directory; a single file is `check`'s.
  TestSingleFile,
  // `compile` needs something to compile: a file or `--stdin`.
  CompileNeedsInput,
  // Reading the pipe and also naming an input is a contradiction.
  CompileInputWithStdin,
  // `--stdin` names no file, so the output needs a name.
  CompileStdinNeedsOutput,
  // `check` takes a directory or `--file`, not both.
  CheckFileWithInput,
  // `--no-std` and `--deps` select the prelude of a single file, so
  // they only mean anything for `compile`.
  DepsWithoutCompile,
  // `--json` reports a result a tool reads, and only the verbs that
  // produce one accept it.
  JsonWithoutResult,
  // `--release` is the release profile under another name; naming both
  // it and `--profile` leaves neither standing.
  ReleaseWithProfile,
  // Reading the pipe and also naming files is a contradiction.
  FmtStdinWithFiles,
  // A bundle directory was named without asking for a profile.
  ProfileOutWithoutProfiler,
  // The same profiler was named more than once.
  DuplicateProfiler,
  // A memory profile's sampling rate must be positive.
  MemorySampleRateInvalid,
};

// Semantic validation of a parsed config, kept separate from grammar
// parsing: parse_args owns argv syntax, this owns field combinations.
// Pure: no I/O, no output; the caller renders the failure.
base::Result<void, ConfigError> validate_cli_config(const CliConfig& config);

// The detail for a config failure, in the invocation's language.
std::string describe_config_error(ConfigError error, i18n::Language language);

}  // namespace cli
