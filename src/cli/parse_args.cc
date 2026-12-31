// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "cli/parse_args.h"

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cli/cli_config.h"
#include "cli/completion.h"
#include "cli/converters.h"  // IWYU pragma: keep
#include "cli/suggest.h"
#include "cli/usage.h"
#include "cli/version.h"
#include "codegen/backend.h"
#include "codegen/target.h"
#include "debug/fatal.h"
#include "diag/origin.h"
#include "fpag/arg/arg.h"
#include "fpag/arg/command.h"
#include "fpag/arg/error_code.h"
#include "fpag/arg/matches.h"
#include "fpag/arg/parse_error.h"
#include "fpag/arg/parse_result.h"
#include "fpag/arg/parse_status.h"
#include "fpag/arg/parser.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/term/color_mode.h"
#include "i18n/language.h"
#include "i18n/messages.h"
#include "opt/options.h"
#include "path/path.h"
#include "pipeline/emit_mode.h"
#include "pipeline/vcs.h"
#include "pkg/profile.h"
#include "target/target.h"
#include "testgen/driver.h"

namespace cli {

namespace {

// The choices for `--target`: the host plus every target the toolchain
// knows. Built once.
const std::vector<std::string>& target_choices() {
  static const std::vector<std::string> choices = [] {
    std::vector<std::string> list = {"host"};
    for (const target::Descriptor& d : target::KNOWN_TARGETS) {
      list.emplace_back(d.triple);
    }
    return list;
  }();
  return choices;
}

ConfigOrigin origin_for(const arg::Matches& matches, std::string_view name) {
  return ConfigOrigin{
      .argument_index = matches.argument_index(name),
      .value_index = matches.value_index(name),
  };
}

base::Result<CliConfig, ParseFailure> extract_from_matches(
    arg::Matches&& matches) {
  CliConfig c{};
  c.quiet = matches.get<bool>("quiet").unwrap_or(c.quiet);
  c.timings = matches.has("timings");
  // A bare --timings requests the brief report; =full keeps every
  // phase, and anything else is rejected by the choice list before now.
  c.timings_full =
      c.timings &&
      matches.get<std::string_view>("timings").unwrap_or("") == "full";
  if (matches.has("time-trace")) {
    c.time_trace = matches.get<std::string_view>("time-trace").unwrap_or("");
    if (c.time_trace.empty()) {
      ParseFailure failure;
      failure.errors.emplace_back(arg::ErrorCode::MissingValueForOption,
                                  "--time-trace", "");
      return base::make_err(std::move(failure));
    }
  }
  c.json = matches.get<bool>("json").unwrap_or(c.json);
  c.provenance.json = origin_for(matches, "json");
  c.provenance.target = origin_for(matches, "target");
  c.provenance.backend = origin_for(matches, "backend");
  c.provenance.profile = origin_for(matches, "profile");
  c.provenance.release = origin_for(matches, "release");
  c.provenance.optimize = origin_for(matches, "optimize");
  c.provenance.opt_level = origin_for(matches, "opt-level");
  c.provenance.linker = origin_for(matches, "linker");
  c.provenance.output = origin_for(matches, "output");
  c.provenance.emit = origin_for(matches, "emit");
  c.provenance.deps = origin_for(matches, "deps");
  c.provenance.all_targets = origin_for(matches, "all-targets");
  c.provenance.fmt_stdin = origin_for(matches, "stdin");
  // A count the parser cannot read is a rejected command line rather than a
  // default nobody asked for, so it is reported the way the parser reports
  // the rest. Zero is refused with it: no thread is not a count of one.
  if (matches.has("jobs")) {
    const std::string asked{
        matches.get<std::string_view>("jobs").unwrap_or("")};
    const u32 count = matches.get<u32>("jobs").unwrap_or(0);
    if (count == 0) {
      ParseFailure failure;
      failure.errors.emplace_back(arg::ErrorCode::InvalidValue, "--jobs",
                                  asked);
      return base::make_err(std::move(failure));
    }
    c.jobs = count;
  }
  c.color_mode = matches.get<term::ColorMode>("color").unwrap_or(c.color_mode);
  c.language = matches.get<i18n::Language>("lang").unwrap_or(c.language);
  // The directory is entered before anything resolves a path, so the
  // value is only carried; empty means the caller's own directory.
  if (matches.has("directory")) {
    c.directory = matches.get<std::string_view>("directory").unwrap_or("");
  }
  if (matches.has("config-dir")) {
    c.config_dir = matches.get<std::string_view>("config-dir").unwrap_or("");
  }
  if (matches.has("manifest")) {
    c.manifest = matches.get<std::string_view>("manifest").unwrap_or("");
  }

  const std::string_view selected = matches.selected_command();
  if (selected == "build") {
    c.subcommand = Subcommand::Build;
  } else if (selected == "compile") {
    c.subcommand = Subcommand::Compile;
  } else if (selected == "run") {
    c.subcommand = Subcommand::Run;
  } else if (selected == "new") {
    c.subcommand = Subcommand::New;
  } else if (selected == "init") {
    c.subcommand = Subcommand::Init;
  } else if (selected == "clean") {
    c.subcommand = Subcommand::Clean;
  } else if (selected == "check") {
    c.subcommand = Subcommand::Check;
  } else if (selected == "test") {
    c.subcommand = Subcommand::Test;
  } else if (selected == "fmt") {
    c.subcommand = Subcommand::Fmt;
  } else if (selected == "lint") {
    c.subcommand = Subcommand::Lint;
  } else if (selected == "lsp") {
    c.subcommand = Subcommand::Lsp;
  } else if (selected == "completion") {
    c.subcommand = Subcommand::Completion;
  }
  c.release = matches.get<bool>("release").unwrap_or(false);
  // `--release` selects the release profile; `--profile` names a profile
  // explicitly. Validation refuses the two together rather than letting
  // one silently stand in for the other.
  c.profile_given = matches.has("profile");
  if (c.profile_given) {
    c.profile = matches.get<std::string_view>("profile").unwrap_or(c.profile);
  } else if (c.release) {
    c.profile = "release";
  }
  // `--on-panic` overrides the selected profile's key; the choices above
  // already rejected any other spelling.
  if (auto behavior = matches.get<pkg::OnPanic>("on-panic"); behavior.is_ok()) {
    c.on_panic = std::move(behavior).unwrap();
  }
  // The boolean profile keys, spelled on/off like every other key's
  // override. `--optimize` stays as the coarse spelling of
  // `--opt-level`; validation refuses the two together.
  if (auto setting = matches.get<pkg::OnOff>("optimize"); setting.is_ok()) {
    c.optimize = std::move(setting).unwrap() == pkg::OnOff::On;
  }
  if (auto level = matches.get<opt::OptLevel>("opt-level"); level.is_ok()) {
    c.opt_level = std::move(level).unwrap();
  }
  if (auto level = matches.get<pkg::DebugInfoLevel>("debug-info");
      level.is_ok()) {
    c.debug_info = std::move(level).unwrap();
  }
  if (auto setting = matches.get<pkg::OnOff>("overflow-checks");
      setting.is_ok()) {
    c.overflow_checks = std::move(setting).unwrap() == pkg::OnOff::On;
  }
  if (auto setting = matches.get<pkg::OnOff>("asserts"); setting.is_ok()) {
    c.asserts = std::move(setting).unwrap() == pkg::OnOff::On;
  }
  // The sanitizers, one comma list: `address` today. A name the
  // compiler does not know is a parse failure, the same way an unknown
  // optimizer feature is.
  if (matches.has("sanitize")) {
    u8 mask = pkg::SanitizerNone;
    const std::string_view list =
        matches.get<std::string_view>("sanitize").unwrap_or("");
    usize at = 0;
    bool valid = true;
    while (at <= list.size()) {
      const usize comma = list.find(',', at);
      const std::string_view name = list.substr(
          at, comma == std::string_view::npos ? std::string_view::npos
                                              : comma - at);
      if (!name.empty()) {
        if (const std::optional<u8> sanitizer =
                pkg::sanitizer_from_name(name)) {
          mask |= *sanitizer;
        } else {
          valid = false;
        }
      }
      if (comma == std::string_view::npos) {
        break;
      }
      at = comma + 1;
    }
    if (!valid) {
      ParseFailure failure;
      failure.errors.emplace_back(arg::ErrorCode::InvalidValue, "sanitize",
                                  "must be a comma list of address");
      return base::make_err(std::move(failure));
    }
    if (mask != pkg::SanitizerNone) {
      c.sanitize = mask;
    }
  }
  c.opt_list = matches.get<bool>("list-optimizations").unwrap_or(false);
  if (auto overrides = matches.get_all<opt::OptOverride>("opt");
      overrides.is_ok()) {
    c.opt_overrides = std::move(overrides).unwrap();
  } else if (std::move(overrides).unwrap_err() != arg::GetError::OutOfRange) {
    ParseFailure failure;
    failure.errors.emplace_back(
        arg::ErrorCode::InvalidValue, "opt",
        "must be NAME=on or NAME=off with a known optimizer feature");
    return base::make_err(std::move(failure));
  }
  // The choices above already rejected anything else, so an unknown value
  // here means the default, not an error to report a second time.
  c.stdin_source = matches.get<bool>("stdin").unwrap_or(false);
  c.fmt_check = matches.get<bool>("check").unwrap_or(c.fmt_check);
  c.fmt_stdin = matches.get<bool>("stdin").unwrap_or(c.fmt_stdin);
  c.fmt_stdout = matches.get<bool>("stdout").unwrap_or(c.fmt_stdout);
  c.fmt_diff = matches.get<bool>("diff").unwrap_or(c.fmt_diff);
  if (auto names = matches.get_all<std::string_view>("exclude");
      names.is_ok()) {
    for (std::string_view name : std::move(names).unwrap()) {
      if (!name.empty()) {
        c.fmt_exclude.push_back(name);
      }
    }
  }
  if (auto transport = matches.get<std::string_view>("transport");
      transport.is_ok()) {
    c.lsp_transport = std::move(transport).unwrap() == "tcp"
                          ? CliConfig::LspTransport::Tcp
                          : CliConfig::LspTransport::Stdio;
  }
  c.lsp_host = matches.get<std::string_view>("host").unwrap_or(c.lsp_host);
  c.lsp_port = matches.get<std::string_view>("port").unwrap_or(c.lsp_port);
  c.lint_fix = matches.get<bool>("fix").unwrap_or(c.lint_fix);
  c.lint_list_rules =
      matches.get<bool>("list-rules").unwrap_or(c.lint_list_rules);
  c.lint_deny_warnings =
      matches.get<bool>("deny-warnings").unwrap_or(c.lint_deny_warnings);
  c.lint_no_borrow_checks =
      matches.get<bool>("no-borrow-checks").unwrap_or(c.lint_no_borrow_checks);
  // The level overrides are repeatable and read in the order the flags
  // were given, so a later flag of the same kind wins over an earlier
  // one; across kinds the caller applies deny over warn over allow.
  if (auto names = matches.get_all<std::string_view>("allow"); names.is_ok()) {
    for (std::string_view name : std::move(names).unwrap()) {
      if (!name.empty()) {
        c.lint_allow.push_back(name);
      }
    }
  }
  if (auto names = matches.get_all<std::string_view>("warn"); names.is_ok()) {
    for (std::string_view name : std::move(names).unwrap()) {
      if (!name.empty()) {
        c.lint_warn.push_back(name);
      }
    }
  }
  if (auto names = matches.get_all<std::string_view>("deny"); names.is_ok()) {
    for (std::string_view name : std::move(names).unwrap()) {
      if (!name.empty()) {
        c.lint_deny.push_back(name);
      }
    }
  }
  for (const arg::MatchedValue& entry : matches.find_all("mod")) {
    if (!entry.value.empty()) {
      c.mods.emplace_back(entry.value);
    }
  }
  c.emit = matches.get<pipeline::EmitMode>("emit").unwrap_or(
      pipeline::EmitMode::Executable);
  // A command that names no backend keeps None, and the pipeline resolves
  // it against the target; the converter already rejected a spelling this
  // build does not know.
  c.backend = matches.get<codegen::Backend>("backend").unwrap_or(c.backend);
  c.asm_syntax =
      matches.get<codegen::AsmSyntax>("x86-asm-syntax").unwrap_or(c.asm_syntax);
  c.target = matches.get<codegen::Target>("target").unwrap_or(c.target);
  c.output = matches.get<std::string_view>("output").unwrap_or(c.output);
  c.linker = matches.get<std::string_view>("linker").unwrap_or(c.linker);
  if (auto link_args = matches.get_all<std::string_view>("link-args");
      link_args.is_ok()) {
    for (std::string_view argument : std::move(link_args).unwrap()) {
      if (!argument.empty()) {
        c.link_args.push_back(argument);
      }
    }
  }
  c.test_filter = matches.get<std::string_view>("filter").unwrap_or("");
  c.test_list = matches.get<bool>("list").unwrap_or(false);
  c.test_no_run = matches.get<bool>("no-run").unwrap_or(false);
  // The choices above already rejected any other spelling, so an absent
  // flag leaves the default standing rather than reporting twice.
  const std::string_view execution =
      matches.get<std::string_view>("execution").unwrap_or("multi-process");
  c.test_execution = execution == "single-thread"
                         ? testgen::Execution::SingleThread
                         : testgen::Execution::MultiProcess;
  c.no_std = matches.get<bool>("no-std").unwrap_or(false);
  c.no_cache = matches.get<bool>("no-cache").unwrap_or(false);
  c.allow_unsupported_targets =
      matches.get<bool>("allow-unsupported-targets").unwrap_or(false);
  if (auto names = matches.get_all<std::string_view>("target"); names.is_ok()) {
    for (std::string_view name : std::move(names).unwrap()) {
      c.target_list.emplace_back(name);
    }
  }
  if (auto names = matches.get_all<std::string_view>("feature");
      names.is_ok()) {
    for (std::string_view name : std::move(names).unwrap()) {
      c.feature_list.emplace_back(name);
    }
  }
  c.all_targets = matches.get<bool>("all-targets").unwrap_or(false);
  // The clean-only flags are declared on `clean`, so the default stands
  // wherever they are absent.
  c.clean_cache_only = matches.get<bool>("cache").unwrap_or(false);
  c.clean_dry_run = matches.get<bool>("dry-run").unwrap_or(false);
  c.freestanding = matches.get<bool>("freestanding").unwrap_or(false);
  c.split_dwarf = matches.get<bool>("split-dwarf").unwrap_or(false);
  // `vcs` is declared on `new` and `init` only, so the default
  // stands wherever it is absent.
  c.vcs = matches.get<pipeline::Vcs>("vcs").unwrap_or(c.vcs);
  // `project` is declared on `new` and `init` only, like `vcs`.
  c.project = matches.get<std::string_view>("project").unwrap_or(c.project);
  // `full` is declared on `new` and `init` only.
  c.full = matches.get<bool>("full").unwrap_or(c.full);
  for (const arg::MatchedValue& entry : matches.find_all("deps")) {
    if (!entry.value.empty()) {
      c.deps.push_back(entry.value);
      c.provenance.deps_all.push_back(ConfigOrigin{
          .argument_index = entry.argument_index,
          .value_index = entry.value_index,
      });
    }
  }
  for (const arg::MatchedValue& entry : matches.find_all("alias")) {
    if (!entry.value.empty()) {
      c.alias_list.emplace_back(entry.value);
    }
  }

  const std::span<const std::string_view> positionals = matches.positionals();
  if (c.subcommand == Subcommand::Completion) {
    if (positionals.size() != 1) {
      ParseFailure failure;
      failure.errors.emplace_back(arg::ErrorCode::InvalidValue, "positional",
                                  "the completion takes one shell argument");
      return base::make_err(std::move(failure));
    }
    c.completion_shell = std::string(positionals[0]);
    if (!known_completion_shell(c.completion_shell)) {
      ParseFailure failure;
      failure.errors.emplace_back(arg::ErrorCode::InvalidValue, "positional",
                                  "must be one of bash, zsh, fish, powershell");
      return base::make_err(std::move(failure));
    }
    return base::make_ok(c);
  }
  if (c.subcommand == Subcommand::Fmt) {
    // Positionals are what the plan formats: a path the filesystem holds
    // as a file joins directly, a directory joins the files its package
    // declares. The query itself runs where the context lives.
    for (std::string_view name : positionals) {
      if (!name.empty()) {
        c.fmt_files.push_back(name);
      }
    }
  } else if (!positionals.empty()) {
    c.input = positionals[0];
    if (c.subcommand == Subcommand::Build ||
        c.subcommand == Subcommand::Check || c.subcommand == Subcommand::Lint) {
      // These verbs act on every directory they are named: the first
      // positional is the config's input, the rest are more of the
      // same, each a root of its own.
      c.extra_roots.assign(positionals.begin() + 1, positionals.end());
    } else {
      c.program_args.assign(positionals.begin() + 1, positionals.end());
    }
  }

  return base::make_ok(c);
}

namespace {

diag::Origin argument_origin_for(const ConfigOrigin& origin,
                                 std::string_view name,
                                 std::string_view value,
                                 std::span<const std::string_view> args) {
  diag::Origin out =
      diag::argument_origin(static_cast<u32>(origin.argument_index), {});
  diag::ArgumentOrigin& argument = out.storage.argument;
  argument.value_index = static_cast<u32>(origin.value_index);
  argument.name = name;
  argument.has_name = true;
  argument.value = value;
  argument.has_value = true;
  if (origin.argument_index < args.size()) {
    argument.token = args[origin.argument_index];
  }
  return out;
}

// The tokens are still at hand only here, so the repeatable and named
// selections a later stage may blame are resolved to origins now.
void materialize_origins(CliConfig& config,
                         std::span<const std::string_view> args) {
  config.provenance.deps_origins.reserve(config.provenance.deps_all.size());
  for (usize i = 0; i < config.provenance.deps_all.size(); ++i) {
    config.provenance.deps_origins.push_back(argument_origin_for(
        config.provenance.deps_all[i], "deps", config.deps[i], args));
  }
  if (config.profile_given &&
      config.provenance.profile.argument_index != arg::NO_ARGUMENT_INDEX) {
    config.provenance.profile_origin = argument_origin_for(
        config.provenance.profile, "profile", config.profile, args);
  }
}

}  // namespace

ParseOutcome to_outcome(arg::Parser& parser,
                        std::span<const std::string_view> args,
                        arg::ParseResult<arg::Matches>&& result) {
  switch (result.status()) {
    case arg::ParseStatus::Success: {
      auto extracted = extract_from_matches(std::move(result).unwrap());
      if (extracted.is_err()) {
        return std::move(extracted).unwrap_err();
      }
      CliConfig config = std::move(extracted).unwrap();
      materialize_origins(config, args);
      // Package-target commands take a directory positionally (compile
      // alone keeps its file positional, being the language's
      // machine-facing entry point).
      if (config.subcommand == Subcommand::Build ||
          config.subcommand == Subcommand::Check ||
          config.subcommand == Subcommand::Fmt ||
          config.subcommand == Subcommand::Lint) {
        for (const std::string_view root : config.roots()) {
          if (!path::has_source_extension(root)) {
            continue;
          }
          ParseFailure failure;
          arg::ParseError error(arg::ErrorCode::InvalidValue, "positional",
                                "must be a package or project directory");
          failure.errors.push_back(std::move(error));
          return failure;
        }
      }
      if (config.subcommand == Subcommand::None) {
        if (!config.input.empty()) {
          UnknownSubcommand unknown{std::string(config.input), ""};
          if (auto suggestion =
                  suggest_subcommand(parser.root_command(), unknown.name)) {
            unknown.suggestion = std::move(*suggestion);
          }
          return unknown;
        }
        return NoSubcommand{};
      }
      return config;
    }
    case arg::ParseStatus::Error: {
      ParseFailure failure{std::move(result).unwrap_err(), {}};
      for (usize i = 0; i < failure.errors.size(); ++i) {
        const arg::ParseError& error = failure.errors[i];
        if (error.code != arg::ErrorCode::UnknownLongOption) {
          continue;
        }
        if (auto suggestion =
                suggest_flag(parser.root_command(), args, error.context)) {
          failure.suggestions.push_back({i, std::move(*suggestion)});
        }
      }
      return failure;
    }
    case arg::ParseStatus::HelpRequested: return HelpRequested{};
    case arg::ParseStatus::VersionRequested: return VersionRequested{};
    default: UNREACHABLE();
  }
}

arg::CommandBuilder build_subcommand(std::string name, std::string about) {
  arg::CommandBuilder builder(std::move(name));
  builder.about(std::move(about));
  return builder;
}

arg::Arg vcs_arg(const UsageText& usage) {
  return arg::ArgBuilder("vcs")
      .help(usage.text(i18n::Key::CliVcsHelp))
      .choices({"git", "none"})
      .default_value("git")
      .build();
}

arg::Arg project_arg(const UsageText& usage) {
  return arg::ArgBuilder("project")
      .help(usage.text(i18n::Key::CliProjectHelp))
      .default_value("")
      .build();
}

arg::Arg full_arg(const UsageText& usage) {
  return arg::ArgBuilder("full")
      .help(usage.text(i18n::Key::CliFullHelp))
      .is_flag(true)
      .build();
}

// The flag every subcommand with human narration accepts: the run is
// none quieter about what it was asked to do, it just stops
// announcing it. Diagnostics and explicit requests are not narration.
void add_quiet_arg(arg::CommandBuilder& cmd, const UsageText& usage) {
  cmd.add_arg(arg::ArgBuilder("quiet")
                  .short_name('q')
                  .help(usage.text(i18n::Key::CliQuietHelp))
                  .is_flag(true)
                  .build());
}

// The flags every command that compiles accepts, kept in one place so a
// new build-shaping flag is spelled the same way everywhere it is
// accepted. Commands that never reach the code generator take none of
// these: `check` and `lint` analyze without emitting, so they refuse the
// flags rather than accept dead ones.
void add_profile_args(arg::CommandBuilder& cmd, const UsageText& usage) {
  cmd.add_arg(arg::ArgBuilder("release")
                  .help(usage.text(i18n::Key::CliReleaseHelp))
                  .is_flag(true)
                  .build())
      .add_arg(arg::ArgBuilder("profile")
                   .help(usage.text(i18n::Key::CliProfileHelp))
                   .value_name("NAME")
                   .build())
      .add_arg(arg::ArgBuilder("on-panic")
                   .help(usage.text(i18n::Key::CliOnPanicHelp))
                   .choices({"abort", "backtrace"})
                   .build())
      .add_arg(arg::ArgBuilder("optimize")
                   .help(usage.text(i18n::Key::CliOptimizeHelp))
                   .choices({"on", "off"})
                   .build())
      .add_arg(arg::ArgBuilder("opt-level")
                   .help(usage.text(i18n::Key::CliOptLevelHelp))
                   .choices({"o0", "o1", "o2", "o3", "os", "oz"})
                   .build())
      .add_arg(arg::ArgBuilder("debug-info")
                   .help(usage.text(i18n::Key::CliDebugInfoHelp))
                   .choices({"off", "line", "full"})
                   .build())
      .add_arg(arg::ArgBuilder("overflow-checks")
                   .help(usage.text(i18n::Key::CliOverflowChecksHelp))
                   .choices({"on", "off"})
                   .build())
      .add_arg(arg::ArgBuilder("asserts")
                   .help(usage.text(i18n::Key::CliAssertsHelp))
                   .choices({"on", "off"})
                   .build())
      .add_arg(arg::ArgBuilder("sanitize")
                   .help(usage.text(i18n::Key::CliSanitizeHelp))
                   .choices({"address", "undefined"})
                   .build())
      .add_arg(arg::ArgBuilder("freestanding")
                   .help(usage.text(i18n::Key::CliFreestandingHelp))
                   .is_flag(true)
                   .build())
      .add_arg(arg::ArgBuilder("split-dwarf")
                   .help(usage.text(i18n::Key::CliSplitDwarfHelp))
                   .is_flag(true)
                   .build());
}

void add_optimizer_args(arg::CommandBuilder& cmd, const UsageText& usage) {
  cmd.add_arg(arg::ArgBuilder("opt")
                  .help(usage.text(i18n::Key::CliOptHelp))
                  .value_name("NAME=on|off")
                  .build())
      .add_arg(arg::ArgBuilder("list-optimizations")
                   .help(usage.text(i18n::Key::CliListOptimizationsHelp))
                   .is_flag(true)
                   .build());
}

void add_backend_arg(arg::CommandBuilder& cmd, const UsageText& usage) {
  cmd.add_arg(arg::ArgBuilder("backend")
                  .help(usage.text(i18n::Key::CliBackendHelp))
                  .choices({"llvm", "direct"})
                  .build());
}

void add_target_arg(arg::CommandBuilder& cmd, const UsageText& usage) {
  cmd.add_arg(arg::ArgBuilder("target")
                  .help(usage.text(i18n::Key::CliTargetHelp))
                  .choices(codegen::target_names())
                  .value_name("TRIPLE")
                  .build());
}

void add_feature_arg(arg::CommandBuilder& cmd, const UsageText& usage) {
  cmd.add_arg(arg::ArgBuilder("feature")
                  .help(usage.text(i18n::Key::CliFeatureHelp))
                  .value_name("NAME")
                  .build());
}

void add_alias_arg(arg::CommandBuilder& cmd, const UsageText& usage) {
  cmd.add_arg(arg::ArgBuilder("alias")
                  .help(usage.text(i18n::Key::CliAliasHelp))
                  .value_name("SPEC=NAME")
                  .build());
}

void add_link_args(arg::CommandBuilder& cmd, const UsageText& usage) {
  cmd.add_arg(arg::ArgBuilder("linker")
                  .help(usage.text(i18n::Key::CliLinkerOverrideHelp))
                  .default_value("")
                  .build())
      .add_arg(arg::ArgBuilder("link-args")
                   .help(usage.text(i18n::Key::CliLinkArgsOverrideHelp))
                   .default_value("")
                   .build());
}

// The tags `--lang` accepts, taken from the catalog rather than written
// out here: a language the cli does not offer is a language the catalogs
// do not cover.
std::vector<std::string> language_choices() {
  std::vector<std::string> choices;
  choices.reserve(i18n::LANGUAGE_TAGS.size());
  for (const i18n::LanguageTag& entry : i18n::LANGUAGE_TAGS) {
    choices.emplace_back(entry.tag);
  }
  return choices;
}

}  // namespace

arg::Parser build_parser(i18n::Language language) {
  const UsageText& usage = usage_text(language);
  arg::CommandBuilder builder(ALCY_PROJECT_NAME, std::string(alcy_version()));
  builder.about(std::string(usage.text(i18n::Key::CliAbout)));
  builder.builtin_enabled(true);
  builder.add_arg(arg::ArgBuilder("color")
                      .help(usage.text(i18n::Key::CliColorHelp))
                      .default_value("auto")
                      .choices({"auto", "always", "never"})
                      .build());
  builder.add_arg(arg::ArgBuilder("lang")
                      .help(usage.text(i18n::Key::CliLangHelp))
                      .default_value(i18n::canonical_tag(i18n::Language::EnUs))
                      .choices(language_choices())
                      .build());
  builder.add_arg(arg::ArgBuilder("timings")
                      .short_name('t')
                      .help(usage.text(i18n::Key::CliTimingsHelp))
                      .choices({"brief", "full"})
                      .default_value("brief")
                      .optional_value()
                      .build());
  builder.add_arg(arg::ArgBuilder("time-trace")
                      .help(usage.text(i18n::Key::CliTimeTraceHelp))
                      .value_name("PATH")
                      .build());
  builder.add_arg(arg::ArgBuilder("json")
                      .help(usage.text(i18n::Key::CliJsonHelp))
                      .is_flag(true)
                      .build());
  builder.add_arg(arg::ArgBuilder("jobs")
                      .short_name('j')
                      .help(usage.text(i18n::Key::CliJobsHelp))
                      .value_name("N")
                      .build());
  builder.add_arg(arg::ArgBuilder("directory")
                      .short_name('C')
                      .help(usage.text(i18n::Key::CliDirectoryHelp))
                      .value_name("DIR")
                      .build());
  builder.add_arg(arg::ArgBuilder("config-dir")
                      .help(usage.text(i18n::Key::CliConfigDirHelp))
                      .value_name("DIR")
                      .build());
  {
    arg::CommandBuilder build_cmd = build_subcommand(
        "build", std::string(usage.text(i18n::Key::CliBuildAbout)));
    add_profile_args(build_cmd, usage);
    add_optimizer_args(build_cmd, usage);
    build_cmd
        .add_arg(arg::ArgBuilder("output")
                     .short_name('o')
                     .help(usage.text(i18n::Key::CliBuildOutputHelp))
                     .default_value("")
                     .build())
        .add_arg(arg::ArgBuilder("emit")
                     .help(usage.text(i18n::Key::CliEmitHelp))
                     .choices({"executable", "object", "asm", "llvm-ir",
                               "llvm-bc", "ir", "ir-bc"})
                     .default_value("executable")
                     .build());
    add_backend_arg(build_cmd, usage);
    build_cmd.add_arg(arg::ArgBuilder("x86-asm-syntax")
                          .help(usage.text(i18n::Key::CliAsmSyntaxHelp))
                          .choices({"att", "intel"})
                          .default_value("att")
                          .build());
    build_cmd.add_arg(arg::ArgBuilder("target")
                          .help(usage.text(i18n::Key::CliBuildTargetHelp))
                          .choices(target_choices())
                          .value_name("TRIPLE")
                          .build());
    build_cmd.add_arg(arg::ArgBuilder("feature")
                          .help(usage.text(i18n::Key::CliFeatureHelp))
                          .value_name("NAME")
                          .build());
    add_alias_arg(build_cmd, usage);
    build_cmd.add_arg(arg::ArgBuilder("all-targets")
                          .help(usage.text(i18n::Key::CliAllTargetsHelp))
                          .is_flag(true)
                          .build());
    build_cmd.add_arg(
        arg::ArgBuilder("allow-unsupported-targets")
            .help(usage.text(i18n::Key::CliAllowUnsupportedTargetsHelp))
            .is_flag(true)
            .build());
    add_link_args(build_cmd, usage);
    build_cmd
        .add_arg(arg::ArgBuilder("no-cache")
                     .help(usage.text(i18n::Key::CliNoCacheHelp))
                     .is_flag(true)
                     .build())
        .add_arg(arg::ArgBuilder("manifest")
                     .help(usage.text(i18n::Key::CliManifestHelp))
                     .value_name("FILE")
                     .build());
    add_quiet_arg(build_cmd, usage);
    builder.add_subcommand(std::move(build_cmd).build());
  }
  {
    arg::CommandBuilder compile_cmd = build_subcommand(
        "compile", std::string(usage.text(i18n::Key::CliCompileAbout)));
    add_profile_args(compile_cmd, usage);
    add_optimizer_args(compile_cmd, usage);
    compile_cmd
        .add_arg(arg::ArgBuilder("output")
                     .short_name('o')
                     .help(usage.text(i18n::Key::CliCompileOutputHelp))
                     .default_value("")
                     .build())
        .add_arg(arg::ArgBuilder("emit")
                     .help(usage.text(i18n::Key::CliEmitHelp))
                     .choices({"executable", "object", "asm", "llvm-ir",
                               "llvm-bc", "ir", "ir-bc"})
                     .default_value("executable")
                     .build());
    add_backend_arg(compile_cmd, usage);
    compile_cmd.add_arg(arg::ArgBuilder("x86-asm-syntax")
                            .help(usage.text(i18n::Key::CliAsmSyntaxHelp))
                            .choices({"att", "intel"})
                            .default_value("att")
                            .build());
    add_target_arg(compile_cmd, usage);
    add_feature_arg(compile_cmd, usage);
    add_alias_arg(compile_cmd, usage);
    compile_cmd
        .add_arg(arg::ArgBuilder("linker")
                     .help(usage.text(i18n::Key::CliCompileLinkerHelp))
                     .default_value("")
                     .build())
        .add_arg(arg::ArgBuilder("link-args")
                     .help(usage.text(i18n::Key::CliCompileLinkArgsHelp))
                     .default_value("")
                     .build())
        .add_arg(arg::ArgBuilder("stdin")
                     .help(usage.text(i18n::Key::CliStdinHelp))
                     .is_flag(true)
                     .build())
        .add_arg(arg::ArgBuilder("no-std")
                     .help(usage.text(i18n::Key::CliNoStdHelp))
                     .is_flag(true)
                     .build())
        .add_arg(arg::ArgBuilder("deps")
                     .help(usage.text(i18n::Key::CliDepsHelp))
                     .default_value("")
                     .build());
    add_quiet_arg(compile_cmd, usage);
    builder.add_subcommand(std::move(compile_cmd).build());
  }
  {
    arg::CommandBuilder run_cmd = build_subcommand(
        "run", std::string(usage.text(i18n::Key::CliRunAbout)));
    add_profile_args(run_cmd, usage);
    add_optimizer_args(run_cmd, usage);
    add_backend_arg(run_cmd, usage);
    add_target_arg(run_cmd, usage);
    add_feature_arg(run_cmd, usage);
    add_alias_arg(run_cmd, usage);
    add_link_args(run_cmd, usage);
    run_cmd
        .add_arg(arg::ArgBuilder("manifest")
                     .help(usage.text(i18n::Key::CliManifestHelp))
                     .value_name("FILE")
                     .build())
        .add_arg(arg::ArgBuilder("no-cache")
                     .help(usage.text(i18n::Key::CliNoCacheHelp))
                     .is_flag(true)
                     .build())
        .add_arg(
            arg::ArgBuilder("allow-unsupported-targets")
                .help(usage.text(i18n::Key::CliAllowUnsupportedTargetsHelp))
                .is_flag(true)
                .build());
    add_quiet_arg(run_cmd, usage);
    builder.add_subcommand(std::move(run_cmd).build());
  }
  {
    arg::CommandBuilder new_cmd = build_subcommand(
        "new", std::string(usage.text(i18n::Key::CliNewAbout)));
    new_cmd.add_arg(vcs_arg(usage))
        .add_arg(project_arg(usage))
        .add_arg(full_arg(usage));
    add_quiet_arg(new_cmd, usage);
    builder.add_subcommand(std::move(new_cmd).build());
  }
  {
    arg::CommandBuilder init_cmd = build_subcommand(
        "init", std::string(usage.text(i18n::Key::CliInitAbout)));
    init_cmd.add_arg(vcs_arg(usage))
        .add_arg(project_arg(usage))
        .add_arg(full_arg(usage));
    add_quiet_arg(init_cmd, usage);
    builder.add_subcommand(std::move(init_cmd).build());
  }
  {
    arg::CommandBuilder clean_cmd = build_subcommand(
        "clean", std::string(usage.text(i18n::Key::CliCleanAbout)));
    clean_cmd
        .add_arg(arg::ArgBuilder("cache")
                     .help(usage.text(i18n::Key::CliCleanCacheHelp))
                     .is_flag(true)
                     .build())
        .add_arg(arg::ArgBuilder("target")
                     .help(usage.text(i18n::Key::CliCleanTargetHelp))
                     .choices(target_choices())
                     .value_name("TRIPLE")
                     .build())
        .add_arg(arg::ArgBuilder("dry-run")
                     .help(usage.text(i18n::Key::CliCleanDryRunHelp))
                     .is_flag(true)
                     .build());
    add_quiet_arg(clean_cmd, usage);
    builder.add_subcommand(std::move(clean_cmd).build());
  }
  {
    arg::CommandBuilder check_cmd = build_subcommand(
        "check", std::string(usage.text(i18n::Key::CliCheckAbout)));
    check_cmd
        .add_arg(arg::ArgBuilder("manifest")
                     .help(usage.text(i18n::Key::CliManifestHelp))
                     .value_name("FILE")
                     .build())
        .add_arg(arg::ArgBuilder("mod")
                     .help(usage.text(i18n::Key::CliCheckModHelp))
                     .value_name("MODULE")
                     .build())
        .add_arg(arg::ArgBuilder("target")
                     .help(usage.text(i18n::Key::CliCheckTargetHelp))
                     .choices(target_choices())
                     .value_name("TRIPLE")
                     .build())
        .add_arg(arg::ArgBuilder("all-targets")
                     .help(usage.text(i18n::Key::CliAllTargetsHelp))
                     .is_flag(true)
                     .build())
        .add_arg(
            arg::ArgBuilder("allow-unsupported-targets")
                .help(usage.text(i18n::Key::CliAllowUnsupportedTargetsHelp))
                .is_flag(true)
                .build());
    add_feature_arg(check_cmd, usage);
    add_alias_arg(check_cmd, usage);
    add_quiet_arg(check_cmd, usage);
    builder.add_subcommand(std::move(check_cmd).build());
  }
  {
    arg::CommandBuilder test_cmd = build_subcommand(
        "test", std::string(usage.text(i18n::Key::CliTestAbout)));
    add_profile_args(test_cmd, usage);
    add_optimizer_args(test_cmd, usage);
    add_backend_arg(test_cmd, usage);
    add_target_arg(test_cmd, usage);
    add_feature_arg(test_cmd, usage);
    add_alias_arg(test_cmd, usage);
    add_link_args(test_cmd, usage);
    test_cmd
        .add_arg(arg::ArgBuilder("manifest")
                     .help(usage.text(i18n::Key::CliManifestHelp))
                     .value_name("FILE")
                     .build())
        .add_arg(arg::ArgBuilder("no-cache")
                     .help(usage.text(i18n::Key::CliNoCacheHelp))
                     .is_flag(true)
                     .build())
        .add_arg(
            arg::ArgBuilder("allow-unsupported-targets")
                .help(usage.text(i18n::Key::CliAllowUnsupportedTargetsHelp))
                .is_flag(true)
                .build())
        .add_arg(arg::ArgBuilder("mod")
                     .help(usage.text(i18n::Key::CliTestModHelp))
                     .value_name("MODULE")
                     .build())
        .add_arg(arg::ArgBuilder("filter")
                     .help(usage.text(i18n::Key::CliTestFilterHelp))
                     .value_name("TEXT")
                     .default_value("")
                     .build())
        .add_arg(arg::ArgBuilder("list")
                     .help(usage.text(i18n::Key::CliTestListHelp))
                     .is_flag(true)
                     .build())
        .add_arg(arg::ArgBuilder("no-run")
                     .help(usage.text(i18n::Key::CliTestNoRunHelp))
                     .is_flag(true)
                     .build())
        .add_arg(arg::ArgBuilder("execution")
                     .help(usage.text(i18n::Key::CliTestExecutionHelp))
                     .choices({"multi-process", "single-thread"})
                     .default_value("multi-process")
                     .build());
    add_quiet_arg(test_cmd, usage);
    builder.add_subcommand(std::move(test_cmd).build());
  }
  {
    arg::CommandBuilder fmt_cmd = build_subcommand(
        "fmt", std::string(usage.text(i18n::Key::CliFmtAbout)));
    fmt_cmd
        .add_arg(arg::ArgBuilder("manifest")
                     .help(usage.text(i18n::Key::CliManifestHelp))
                     .value_name("FILE")
                     .build())
        .add_arg(arg::ArgBuilder("stdin")
                     .help(usage.text(i18n::Key::CliFmtStdinHelp))
                     .is_flag(true)
                     .build())
        .add_arg(arg::ArgBuilder("stdout")
                     .help(usage.text(i18n::Key::CliFmtStdoutHelp))
                     .is_flag(true)
                     .build())
        .add_arg(arg::ArgBuilder("check")
                     .help(usage.text(i18n::Key::CliFmtCheckHelp))
                     .is_flag(true)
                     .build())
        .add_arg(arg::ArgBuilder("diff")
                     .help(usage.text(i18n::Key::CliFmtDiffHelp))
                     .is_flag(true)
                     .build())
        .add_arg(arg::ArgBuilder("exclude")
                     .help(usage.text(i18n::Key::CliFmtExcludeHelp))
                     .default_value("")
                     .build());
    add_quiet_arg(fmt_cmd, usage);
    builder.add_subcommand(std::move(fmt_cmd).build());
  }
  {
    arg::CommandBuilder lint_cmd = build_subcommand(
        "lint", std::string(usage.text(i18n::Key::CliLintAbout)));
    lint_cmd
        .add_arg(arg::ArgBuilder("manifest")
                     .help(usage.text(i18n::Key::CliManifestHelp))
                     .value_name("FILE")
                     .build())
        .add_arg(arg::ArgBuilder("mod")
                     .help(usage.text(i18n::Key::CliLintModHelp))
                     .value_name("MODULE")
                     .build())
        .add_arg(arg::ArgBuilder("fix")
                     .help(usage.text(i18n::Key::CliLintFixHelp))
                     .is_flag(true)
                     .build())
        .add_arg(arg::ArgBuilder("list-rules")
                     .help(usage.text(i18n::Key::CliLintListRulesHelp))
                     .is_flag(true)
                     .build())
        .add_arg(arg::ArgBuilder("deny-warnings")
                     .help(usage.text(i18n::Key::CliLintDenyWarningsHelp))
                     .is_flag(true)
                     .build())
        .add_arg(arg::ArgBuilder("no-borrow-checks")
                     .help(usage.text(i18n::Key::CliLintNoBorrowChecksHelp))
                     .is_flag(true)
                     .build())
        .add_arg(arg::ArgBuilder("allow")
                     .help(usage.text(i18n::Key::CliLintAllowHelp))
                     .default_value("")
                     .build())
        .add_arg(arg::ArgBuilder("warn")
                     .help(usage.text(i18n::Key::CliLintWarnHelp))
                     .default_value("")
                     .build())
        .add_arg(arg::ArgBuilder("deny")
                     .help(usage.text(i18n::Key::CliLintDenyHelp))
                     .default_value("")
                     .build());
    add_quiet_arg(lint_cmd, usage);
    builder.add_subcommand(std::move(lint_cmd).build());
  }
  builder.add_subcommand(
      build_subcommand("lsp", std::string(usage.text(i18n::Key::CliLspAbout)))
          .add_arg(arg::ArgBuilder("transport")
                       .help(usage.text(i18n::Key::CliLspTransportHelp))
                       .choices({"stdio", "tcp"})
                       .default_value("stdio")
                       .build())
          .add_arg(arg::ArgBuilder("host")
                       .help(usage.text(i18n::Key::CliLspHostHelp))
                       .default_value("127.0.0.1")
                       .build())
          .add_arg(arg::ArgBuilder("port")
                       .help(usage.text(i18n::Key::CliLspPortHelp))
                       .value_name("PORT")
                       .default_value("")
                       .build())
          .build());
  builder.add_subcommand(
      build_subcommand("completion",
                       std::string(usage.text(i18n::Key::CliCompletionAbout)))
          .build());
  return arg::Parser(std::move(builder).build());
}

ParseOutcome parse_args(arg::Parser& parser,
                        std::span<const std::string_view> args) {
  return to_outcome(parser, args, parser.try_parse(args));
}

ParseOutcome parse_args(arg::Parser& parser,
                        i32 argc,
                        const char* const* argv) {
  arg::ParseResult<arg::Matches> result = parser.try_parse(argc, argv);
  // Views over argv for flag suggestions, built only when an error may
  // carry one. The parser maps a null entry to an empty view, and so
  // does this.
  std::vector<std::string_view> args;
  if (result.status() == arg::ParseStatus::Error && argv != nullptr) {
    args.reserve(static_cast<usize>(argc > 0 ? argc : 0));
    for (i32 i = 0; i < argc; ++i) {
      args.emplace_back(argv[i] != nullptr ? std::string_view(argv[i])
                                           : std::string_view());
    }
  }
  return to_outcome(parser, args, std::move(result));
}

}  // namespace cli
