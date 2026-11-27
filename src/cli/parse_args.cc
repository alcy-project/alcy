// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "cli/parse_args.h"

#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cli/cli_config.h"
#include "cli/converters.h"  // IWYU pragma: keep
#include "cli/suggest.h"
#include "cli/usage.h"
#include "cli/version.h"
#include "codegen/backend.h"
#include "codegen/target.h"
#include "debug/fatal.h"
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
#include "pipeline/emit_mode.h"
#include "pipeline/vcs.h"
#include "pkg/profile.h"
#include "target/target.h"
#include "testgen/driver.h"

namespace cli {

namespace {

// The choices for `check --target`: the host plus every target the
// toolchain knows. Built once.
const std::vector<std::string>& check_target_choices() {
  static const std::vector<std::string> choices = [] {
    std::vector<std::string> list = {"host"};
    for (const target::Descriptor& d : target::KNOWN_TARGETS) {
      list.emplace_back(d.triple);
    }
    return list;
  }();
  return choices;
}

base::Result<CliConfig, ParseFailure> extract_from_matches(
    arg::Matches&& matches) {
  CliConfig c{};
  c.time_trace = matches.get<bool>("time-trace").unwrap_or(c.time_trace);
  c.json = matches.get<bool>("json").unwrap_or(c.json);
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
  // override.
  if (auto setting = matches.get<pkg::OnOff>("optimize"); setting.is_ok()) {
    c.optimize = std::move(setting).unwrap() == pkg::OnOff::On;
  }
  if (auto setting = matches.get<pkg::OnOff>("overflow-checks");
      setting.is_ok()) {
    c.overflow_checks = std::move(setting).unwrap() == pkg::OnOff::On;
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
  c.file = matches.get<std::string_view>("file").unwrap_or(c.file);
  c.emit = matches.get<pipeline::EmitMode>("emit").unwrap_or(
      pipeline::EmitMode::Executable);
  // A command that names no backend keeps None, and the pipeline resolves
  // it against the target; the converter already rejected a spelling this
  // build does not know.
  c.backend = matches.get<codegen::Backend>("backend").unwrap_or(c.backend);
  c.asm_syntax =
      matches.get<codegen::AsmSyntax>("asm-syntax").unwrap_or(c.asm_syntax);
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
  c.all_targets = matches.get<bool>("all-targets").unwrap_or(false);
  c.freestanding = matches.get<bool>("freestanding").unwrap_or(false);
  // `vcs` is declared on `new` and `init` only, so the default
  // stands wherever it is absent.
  c.vcs = matches.get<pipeline::Vcs>("vcs").unwrap_or(c.vcs);
  // `suite` is declared on `new` and `init` only, like `vcs`.
  c.suite = matches.get<std::string_view>("suite").unwrap_or(c.suite);
  // `full` is declared on `new` and `init` only.
  c.full = matches.get<bool>("full").unwrap_or(c.full);
  if (auto deps = matches.get_all<std::string_view>("deps"); deps.is_ok()) {
    for (std::string_view fragment : std::move(deps).unwrap()) {
      if (!fragment.empty()) {
        c.deps.push_back(fragment);
      }
    }
  }

  const std::span<const std::string_view> positionals = matches.positionals();
  if (c.subcommand == Subcommand::Fmt) {
    // `--file` names the (possibly single) file to format; positionals
    // are the package directory.
    if (auto files = matches.get_all<std::string_view>("file"); files.is_ok()) {
      for (std::string_view name : std::move(files).unwrap()) {
        if (!name.empty()) {
          c.fmt_files.push_back(name);
        }
      }
      c.file = {};
    }
    if (!positionals.empty()) {
      c.input = positionals[0];
      c.program_args.assign(positionals.begin() + 1, positionals.end());
    }
  } else if (!positionals.empty()) {
    c.input = positionals[0];
    c.program_args.assign(positionals.begin() + 1, positionals.end());
  }

  return base::make_ok(c);
}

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
      // Package-target commands take a directory positionally; a single
      // file must be named with `--file` (compile alone keeps its file
      // positional, being the language's machine-facing entry point).
      if (config.subcommand == Subcommand::Build ||
          config.subcommand == Subcommand::Check ||
          config.subcommand == Subcommand::Fmt ||
          config.subcommand == Subcommand::Lint) {
        if (!config.input.empty() && config.input.size() > 3 &&
            config.input.substr(config.input.size() - 3) == ".al") {
          ParseFailure failure;
          arg::ParseError error(
              arg::ErrorCode::InvalidValue, "positional",
              "must be a package or suite directory; use --file");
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

arg::Arg suite_arg(const UsageText& usage) {
  return arg::ArgBuilder("suite")
      .help(usage.text(i18n::Key::CliSuiteHelp))
      .default_value("")
      .build();
}

arg::Arg full_arg(const UsageText& usage) {
  return arg::ArgBuilder("full")
      .help(usage.text(i18n::Key::CliFullHelp))
      .is_flag(true)
      .build();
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
  builder.add_arg(arg::ArgBuilder("time-trace")
                      .short_name('t')
                      .help(usage.text(i18n::Key::CliTimeTraceHelp))
                      .is_flag(true)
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
  builder.add_subcommand(
      build_subcommand("build",
                       std::string(usage.text(i18n::Key::CliBuildAbout)))
          .add_arg(arg::ArgBuilder("release")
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
                       .value_name("BEHAVIOR")
                       .build())
          .add_arg(arg::ArgBuilder("optimize")
                       .help(usage.text(i18n::Key::CliOptimizeHelp))
                       .choices({"on", "off"})
                       .value_name("ON|OFF")
                       .build())
          .add_arg(arg::ArgBuilder("overflow-checks")
                       .help(usage.text(i18n::Key::CliOverflowChecksHelp))
                       .choices({"on", "off"})
                       .value_name("ON|OFF")
                       .build())
          .add_arg(arg::ArgBuilder("opt")
                       .help(usage.text(i18n::Key::CliOptHelp))
                       .value_name("NAME=ON|OFF")
                       .build())
          .add_arg(arg::ArgBuilder("list-optimizations")
                       .help(usage.text(i18n::Key::CliListOptimizationsHelp))
                       .is_flag(true)
                       .build())
          .add_arg(arg::ArgBuilder("freestanding")
                       .help(usage.text(i18n::Key::CliFreestandingHelp))
                       .is_flag(true)
                       .build())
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
                       .build())
          .add_arg(arg::ArgBuilder("backend")
                       .help(usage.text(i18n::Key::CliBackendHelp))
                       .choices({"llvm", "direct"})
                       .value_name("NAME")
                       .build())
          .add_arg(arg::ArgBuilder("asm-syntax")
                       .help(usage.text(i18n::Key::CliAsmSyntaxHelp))
                       .choices({"att", "intel"})
                       .default_value("att")
                       .build())
          .add_arg(arg::ArgBuilder("target")
                       .help(usage.text(i18n::Key::CliTargetHelp))
                       .choices(codegen::target_names())
                       .value_name("TRIPLE")
                       .build())
          .add_arg(
              arg::ArgBuilder("allow-unsupported-targets")
                  .help(usage.text(i18n::Key::CliAllowUnsupportedTargetsHelp))
                  .is_flag(true)
                  .build())
          .add_arg(arg::ArgBuilder("linker")
                       .help(usage.text(i18n::Key::CliLinkerOverrideHelp))
                       .default_value("")
                       .build())
          .add_arg(arg::ArgBuilder("link-args")
                       .help(usage.text(i18n::Key::CliLinkArgsOverrideHelp))
                       .default_value("")
                       .build())
          .add_arg(arg::ArgBuilder("no-cache")
                       .help(usage.text(i18n::Key::CliNoCacheHelp))
                       .is_flag(true)
                       .build())
          .add_arg(arg::ArgBuilder("file")
                       .help(usage.text(i18n::Key::CliBuildFileHelp))
                       .default_value("")
                       .build())
          .build());
  builder.add_subcommand(
      build_subcommand("compile",
                       std::string(usage.text(i18n::Key::CliCompileAbout)))
          .add_arg(arg::ArgBuilder("release")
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
                       .value_name("BEHAVIOR")
                       .build())
          .add_arg(arg::ArgBuilder("optimize")
                       .help(usage.text(i18n::Key::CliOptimizeHelp))
                       .choices({"on", "off"})
                       .value_name("ON|OFF")
                       .build())
          .add_arg(arg::ArgBuilder("overflow-checks")
                       .help(usage.text(i18n::Key::CliOverflowChecksHelp))
                       .choices({"on", "off"})
                       .value_name("ON|OFF")
                       .build())
          .add_arg(arg::ArgBuilder("opt")
                       .help(usage.text(i18n::Key::CliOptHelp))
                       .value_name("NAME=ON|OFF")
                       .build())
          .add_arg(arg::ArgBuilder("list-optimizations")
                       .help(usage.text(i18n::Key::CliListOptimizationsHelp))
                       .is_flag(true)
                       .build())
          .add_arg(arg::ArgBuilder("freestanding")
                       .help(usage.text(i18n::Key::CliFreestandingHelp))
                       .is_flag(true)
                       .build())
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
                       .build())
          .add_arg(arg::ArgBuilder("backend")
                       .help(usage.text(i18n::Key::CliBackendHelp))
                       .choices({"llvm", "direct"})
                       .value_name("NAME")
                       .build())
          .add_arg(arg::ArgBuilder("asm-syntax")
                       .help(usage.text(i18n::Key::CliAsmSyntaxHelp))
                       .choices({"att", "intel"})
                       .default_value("att")
                       .build())
          .add_arg(arg::ArgBuilder("target")
                       .help(usage.text(i18n::Key::CliTargetHelp))
                       .choices(codegen::target_names())
                       .value_name("TRIPLE")
                       .build())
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
                       .build())
          .build());
  builder.add_subcommand(
      build_subcommand("run", std::string(usage.text(i18n::Key::CliRunAbout)))
          .add_arg(arg::ArgBuilder("release")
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
                       .value_name("BEHAVIOR")
                       .build())
          .add_arg(arg::ArgBuilder("no-cache")
                       .help(usage.text(i18n::Key::CliNoCacheHelp))
                       .is_flag(true)
                       .build())
          .add_arg(arg::ArgBuilder("optimize")
                       .help(usage.text(i18n::Key::CliOptimizeHelp))
                       .choices({"on", "off"})
                       .value_name("ON|OFF")
                       .build())
          .add_arg(arg::ArgBuilder("overflow-checks")
                       .help(usage.text(i18n::Key::CliOverflowChecksHelp))
                       .choices({"on", "off"})
                       .value_name("ON|OFF")
                       .build())
          .add_arg(arg::ArgBuilder("freestanding")
                       .help(usage.text(i18n::Key::CliFreestandingHelp))
                       .is_flag(true)
                       .build())
          .add_arg(arg::ArgBuilder("target")
                       .help(usage.text(i18n::Key::CliTargetHelp))
                       .choices(codegen::target_names())
                       .value_name("TRIPLE")
                       .build())
          .add_arg(
              arg::ArgBuilder("allow-unsupported-targets")
                  .help(usage.text(i18n::Key::CliAllowUnsupportedTargetsHelp))
                  .is_flag(true)
                  .build())
          .add_arg(arg::ArgBuilder("linker")
                       .help(usage.text(i18n::Key::CliLinkerOverrideHelp))
                       .default_value("")
                       .build())
          .add_arg(arg::ArgBuilder("link-args")
                       .help(usage.text(i18n::Key::CliLinkArgsOverrideHelp))
                       .default_value("")
                       .build())
          .build());
  builder.add_subcommand(
      build_subcommand("new", std::string(usage.text(i18n::Key::CliNewAbout)))
          .add_arg(vcs_arg(usage))
          .add_arg(suite_arg(usage))
          .add_arg(full_arg(usage))
          .build());
  builder.add_subcommand(
      build_subcommand("init", std::string(usage.text(i18n::Key::CliInitAbout)))
          .add_arg(vcs_arg(usage))
          .add_arg(suite_arg(usage))
          .add_arg(full_arg(usage))
          .build());
  builder.add_subcommand(
      build_subcommand("check",
                       std::string(usage.text(i18n::Key::CliCheckAbout)))
          .add_arg(arg::ArgBuilder("file")
                       .help(usage.text(i18n::Key::CliCheckFileHelp))
                       .default_value("")
                       .build())
          .add_arg(arg::ArgBuilder("target")
                       .help(usage.text(i18n::Key::CliCheckTargetHelp))
                       .value_name("TRIPLE")
                       .choices(check_target_choices())
                       .build())
          .add_arg(arg::ArgBuilder("all-targets")
                       .help(usage.text(i18n::Key::CliAllTargetsHelp))
                       .is_flag(true)
                       .build())
          .add_arg(
              arg::ArgBuilder("allow-unsupported-targets")
                  .help(usage.text(i18n::Key::CliAllowUnsupportedTargetsHelp))
                  .is_flag(true)
                  .build())
          .build());
  builder.add_subcommand(
      build_subcommand("test", std::string(usage.text(i18n::Key::CliTestAbout)))
          .add_arg(arg::ArgBuilder("release")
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
                       .value_name("BEHAVIOR")
                       .build())
          .add_arg(arg::ArgBuilder("optimize")
                       .help(usage.text(i18n::Key::CliOptimizeHelp))
                       .choices({"on", "off"})
                       .value_name("ON|OFF")
                       .build())
          .add_arg(arg::ArgBuilder("overflow-checks")
                       .help(usage.text(i18n::Key::CliOverflowChecksHelp))
                       .choices({"on", "off"})
                       .value_name("ON|OFF")
                       .build())
          .add_arg(arg::ArgBuilder("freestanding")
                       .help(usage.text(i18n::Key::CliFreestandingHelp))
                       .is_flag(true)
                       .build())
          .add_arg(arg::ArgBuilder("linker")
                       .help(usage.text(i18n::Key::CliLinkerOverrideHelp))
                       .default_value("")
                       .build())
          .add_arg(arg::ArgBuilder("link-args")
                       .help(usage.text(i18n::Key::CliLinkArgsOverrideHelp))
                       .default_value("")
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
                       .build())
          .build());
  builder.add_subcommand(
      build_subcommand("fmt", std::string(usage.text(i18n::Key::CliFmtAbout)))
          .add_arg(arg::ArgBuilder("file")
                       .help(usage.text(i18n::Key::CliFmtFileHelp))
                       .default_value("")
                       .build())
          .add_arg(arg::ArgBuilder("stdin")
                       .help("Read the program from standard input.")
                       .is_flag(true)
                       .build())
          .add_arg(arg::ArgBuilder("stdout")
                       .help("Write one file's result to standard output.")
                       .is_flag(true)
                       .build())
          .add_arg(arg::ArgBuilder("check")
                       .help(usage.text(i18n::Key::CliFmtCheckHelp))
                       .is_flag(true)
                       .build())
          .add_arg(arg::ArgBuilder("diff")
                       .help("Show a unified diff instead of writing. A change "
                             "set too scattered to line up is shown as a "
                             "wholesale replacement.")
                       .is_flag(true)
                       .build())
          .add_arg(arg::ArgBuilder("exclude")
                       .help("Skip files whose path ends with this suffix.")
                       .default_value("")
                       .build())
          .build());
  builder.add_subcommand(
      build_subcommand("lint", std::string(usage.text(i18n::Key::CliLintAbout)))
          .add_arg(arg::ArgBuilder("file")
                       .help(usage.text(i18n::Key::CliLintFileHelp))
                       .default_value("")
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
                       .build())
          .build());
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
