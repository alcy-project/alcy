// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "cli/validate.h"

#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "cli/cli_config.h"
#include "diag/builder.h"
#include "diag/diagnostic.h"
#include "diag/origin.h"
#include "fpag/base/result.h"
#include "i18n/language.h"
#include "i18n/messages.h"
#include "path/path.h"

namespace cli {

base::Result<void, ConfigError> validate_cli_config(const CliConfig& config) {
  if (config.subcommand == Subcommand::None) {
    return base::make_err(ConfigError::MissingSubcommand);
  }
  if (config.release && config.profile_given) {
    return base::make_err(ConfigError::ReleaseWithProfile);
  }
  if (config.optimize.has_value() && config.opt_level.has_value()) {
    return base::make_err(ConfigError::OptimizeWithOptLevel);
  }
  if (!config.program_args.empty() && config.subcommand != Subcommand::Run) {
    return base::make_err(ConfigError::UnexpectedProgramArgs);
  }
  if (config.subcommand == Subcommand::Build &&
      path::has_source_extension(config.input)) {
    return base::make_err(ConfigError::BuildSingleFile);
  }
  if (config.subcommand == Subcommand::Run &&
      path::has_source_extension(config.input)) {
    return base::make_err(ConfigError::RunSingleFile);
  }
  if (config.subcommand == Subcommand::Test &&
      path::has_source_extension(config.input)) {
    return base::make_err(ConfigError::TestSingleFile);
  }
  if (config.subcommand == Subcommand::Fmt && config.fmt_stdin &&
      !config.fmt_files.empty()) {
    return base::make_err(ConfigError::FmtStdinWithFiles);
  }
  if (config.subcommand == Subcommand::Compile) {
    if (config.stdin_source && !config.input.empty()) {
      return base::make_err(ConfigError::CompileInputWithStdin);
    }
    if (config.stdin_source && config.output.empty()) {
      return base::make_err(ConfigError::CompileStdinNeedsOutput);
    }
    if (!config.stdin_source && config.input.empty()) {
      return base::make_err(ConfigError::CompileNeedsInput);
    }
  }
  // A module scope names modules of one manifest, so it needs one root.
  if (!config.mods.empty() && config.roots().size() > 1) {
    return base::make_err(ConfigError::ModsWithInput);
  }
  // `--output` names one artifact, so a run that selects several
  // targets can carry neither it nor a module scope.
  if (config.subcommand == Subcommand::Build &&
      (config.all_targets || config.target_list.size() > 1) &&
      !config.output.empty()) {
    return base::make_err(ConfigError::BuildOutputWithTargets);
  }
  // Several roots write nowhere shared: each would name its own
  // artifact, and `--output` names one.
  if (config.subcommand == Subcommand::Build && config.roots().size() > 1 &&
      !config.output.empty()) {
    return base::make_err(ConfigError::OutputWithMultipleRoots);
  }
  // `--manifest` reads the goal package's manifest, and several roots
  // have several of those.
  if (config.roots().size() > 1 && !config.manifest.empty()) {
    return base::make_err(ConfigError::ManifestWithMultipleRoots);
  }
  if (config.subcommand != Subcommand::Compile &&
      (config.no_std || !config.deps.empty())) {
    return base::make_err(ConfigError::DepsWithoutCompile);
  }
  if (config.subcommand == Subcommand::Clean && config.clean_cache_only &&
      !config.target_list.empty()) {
    return base::make_err(ConfigError::CleanCacheWithTarget);
  }
  if (config.json && config.subcommand != Subcommand::Build &&
      config.subcommand != Subcommand::Compile &&
      config.subcommand != Subcommand::Check &&
      config.subcommand != Subcommand::Lint &&
      config.subcommand != Subcommand::Test &&
      config.subcommand != Subcommand::Clean) {
    return base::make_err(ConfigError::JsonWithoutResult);
  }
  return base::make_ok();
}

namespace {

std::optional<diag::Origin> origin_for(const ConfigOrigin& origin,
                                       std::span<const std::string_view> args) {
  if (origin.argument_index == arg::NO_ARGUMENT_INDEX ||
      origin.argument_index >= args.size()) {
    return std::nullopt;
  }
  diag::Origin result =
      diag::argument_origin(origin.argument_index, args[origin.argument_index]);
  result.storage.argument.value_index = origin.value_index;
  return result;
}

void append_config_error_diagnostic_impl(
    diag::DiagBag& bag,
    ConfigError error,
    const CliConfig& config,
    std::span<const std::string_view> args) {
  diag::DiagnosticBuilder builder = bag.build_message(
      diag::Severity::Error, describe_config_error(error, bag.language()));
  if (error == ConfigError::ReleaseWithProfile) {
    const std::optional<diag::Origin> release =
        origin_for(config.provenance.release, args);
    const std::optional<diag::Origin> profile =
        origin_for(config.provenance.profile, args);
    if (release.has_value() && profile.has_value()) {
      const bool release_later = config.provenance.release.argument_index >=
                                 config.provenance.profile.argument_index;
      builder.primary(release_later ? *release : *profile)
          .related(
              release_later ? *profile : *release,
              i18n::text<i18n::Key::CliOtherProfileSelection>(bag.language()));
      (void)builder.emit();
      return;
    }
  }
  if (error == ConfigError::OptimizeWithOptLevel) {
    const std::optional<diag::Origin> optimize =
        origin_for(config.provenance.optimize, args);
    const std::optional<diag::Origin> opt_level =
        origin_for(config.provenance.opt_level, args);
    if (optimize.has_value() && opt_level.has_value()) {
      const bool level_later = config.provenance.opt_level.argument_index >=
                               config.provenance.optimize.argument_index;
      builder.primary(level_later ? *opt_level : *optimize)
          .related(level_later ? *optimize : *opt_level,
                   i18n::text<i18n::Key::CliOtherOptSelection>(bag.language()));
      (void)builder.emit();
      return;
    }
  }
  const ConfigOrigin* origin = nullptr;
  switch (error) {
    case ConfigError::JsonWithoutResult:
      origin = &config.provenance.json;
      break;
    case ConfigError::FmtStdinWithFiles:
    case ConfigError::CompileInputWithStdin:
    case ConfigError::CompileStdinNeedsOutput:
      origin = &config.provenance.fmt_stdin;
      break;
    case ConfigError::DepsWithoutCompile:
      origin = &config.provenance.deps;
      break;
    case ConfigError::BuildOutputWithTargets:
    case ConfigError::OutputWithMultipleRoots:
      origin = &config.provenance.output;
      break;
    case ConfigError::ManifestWithMultipleRoots:
    case ConfigError::ModsWithInput:
    case ConfigError::ReleaseWithProfile:
    case ConfigError::OptimizeWithOptLevel:
    case ConfigError::CleanCacheWithTarget: break;
    case ConfigError::MissingSubcommand:
    case ConfigError::UnexpectedProgramArgs:
    case ConfigError::BuildSingleFile:
    case ConfigError::RunSingleFile:
    case ConfigError::TestSingleFile:
    case ConfigError::CompileNeedsInput: break;
  }
  if (origin != nullptr) {
    if (const std::optional<diag::Origin> value = origin_for(*origin, args);
        value.has_value()) {
      builder.primary(*value);
    }
  }
  (void)builder.emit();
}

}  // namespace

void append_config_error_diagnostic(diag::DiagBag& bag,
                                    ConfigError error,
                                    const CliConfig& config,
                                    std::span<const std::string_view> args) {
  append_config_error_diagnostic_impl(bag, error, config, args);
}

std::string describe_config_error(ConfigError error, i18n::Language language) {
  using i18n::Key;
  switch (error) {
    case ConfigError::MissingSubcommand:
      return i18n::format<Key::CliNoSubcommand>(language);
    case ConfigError::UnexpectedProgramArgs:
      return i18n::format<Key::CliProgramArgsOnlyForRun>(language);
    case ConfigError::BuildSingleFile:
      return i18n::format<Key::CliBuildTakesDirectory>(language);
    case ConfigError::RunSingleFile:
      return i18n::format<Key::CliRunTakesDirectory>(language);
    case ConfigError::TestSingleFile:
      return i18n::format<Key::CliTestTakesDirectory>(language);
    case ConfigError::CompileNeedsInput:
      return i18n::format<Key::CliCompileNeedsInput>(language);
    case ConfigError::CompileInputWithStdin:
      return i18n::format<Key::CliStdinTakesNoInput>(language);
    case ConfigError::CompileStdinNeedsOutput:
      return i18n::format<Key::CliStdinNeedsOutput>(language);
    case ConfigError::DepsWithoutCompile:
      return i18n::format<Key::CliDepsOnlyForCompile>(language);
    case ConfigError::JsonWithoutResult:
      return i18n::format<Key::CliJsonOnlyForResultVerbs>(language);
    case ConfigError::ReleaseWithProfile:
      return i18n::format<Key::CliReleaseWithProfile>(language);
    case ConfigError::OptimizeWithOptLevel:
      return i18n::format<Key::CliOptimizeWithOptLevel>(language);
    case ConfigError::FmtStdinWithFiles:
      return i18n::format<Key::CliFmtStdinTakesNoFiles>(language);
    case ConfigError::ModsWithInput:
      return i18n::format<Key::CliModsWithInput>(language);
    case ConfigError::BuildOutputWithTargets:
      return i18n::format<Key::CliBuildOutputWithTargets>(language);
    case ConfigError::OutputWithMultipleRoots:
      return i18n::format<Key::CliOutputWithMultipleRoots>(language);
    case ConfigError::ManifestWithMultipleRoots:
      return i18n::format<Key::CliManifestWithMultipleRoots>(language);
    case ConfigError::CleanCacheWithTarget:
      return i18n::format<Key::CliCleanCacheWithTarget>(language);
  }
  return i18n::format<Key::CliInvalidConfiguration>(language);
}

}  // namespace cli
