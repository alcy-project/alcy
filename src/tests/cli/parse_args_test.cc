// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "cli/parse_args.h"

#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "cli/cli_config.h"
#include "codegen/backend.h"
#include "codegen/target.h"
#include "diag/origin.h"
#include "doctest/doctest.h"
#include "fpag/arg/arg.h"
#include "fpag/arg/command.h"
#include "fpag/arg/parser.h"
#include "fpag/term/color_mode.h"
#include "ir/type.h"
#include "opt/features.h"
#include "opt/options.h"
#include "pipeline/emit_mode.h"
#include "pipeline/profile.h"
#include "pipeline/vcs.h"
#include "pkg/profile.h"
#include "testgen/driver.h"

namespace cli {

namespace {

ParseOutcome parse(std::span<const std::string_view> args) {
  arg::Parser parser = build_parser();
  return parse_args(parser, args);
}

CliConfig parse_ok(std::span<const std::string_view> args) {
  ParseOutcome outcome = parse(args);
  CHECK(outcome.is<CliConfig>());
  if (!outcome.is<CliConfig>()) {
    return CliConfig{};
  }
  return outcome.get<CliConfig>();
}

}  // namespace

TEST_CASE("Parse build subcommand") {
  const std::string_view args[] = {"alcy", "build", "--release", "mydir"};
  const CliConfig config = parse_ok(args);
  CHECK(config == CliConfig{.timings = false,
                            .timings_full = false,
                            .time_trace = {},
                            .color_mode = term::ColorMode::Auto,
                            .subcommand = Subcommand::Build,
                            .target_list = {},
                            .feature_list = {},
                            .all_targets = false,
                            .allow_unsupported_targets = false,
                            .profile = "release",
                            .release = true,
                            .opt_overrides = {},
                            .opt_list = false,
                            .input = "mydir",
                            .extra_roots = {},
                            .directory = "",
                            .config_dir = "",

                            .manifest = "",
                            .output = "",
                            .mods = {},
                            .completion_shell = "",
                            .linker = "",
                            .link_args = {},
                            .program_args = {},
                            .no_std = false,
                            .deps = {},
                            .alias_list = {},
                            .fmt_check = false,
                            .lint_allow = {},
                            .lint_warn = {},
                            .lint_deny = {},
                            .fmt_files = {},
                            .fmt_stdin = false,
                            .fmt_stdout = false,
                            .fmt_diff = false,
                            .fmt_exclude = {},
                            .vcs = pipeline::Vcs::Git,
                            .project = "",
                            .json = false,
                            .test_filter = "",
                            .test_list = false,
                            .test_no_run = false,
                            .test_execution = testgen::Execution::MultiProcess,
                            .jobs = 0});
}

TEST_CASE("Parse optimizer feature overrides") {
  const std::string_view args[] = {
      "alcy", "build", "--opt", "dce=off", "--opt", "inline-plan=on", "mydir"};
  const CliConfig config = parse_ok(args);
  CHECK(config.opt_overrides.size() == 2);
  if (config.opt_overrides.size() != 2) {
    return;
  }
  CHECK(config.opt_overrides[0].feature == opt::Feature::Dce);
  CHECK(!config.opt_overrides[0].on);
  CHECK(config.opt_overrides[1].feature == opt::Feature::InlinePlan);
  CHECK(config.opt_overrides[1].on);
}

TEST_CASE("An unknown optimizer feature is a parse error") {
  const std::string_view args[] = {"alcy", "build", "--opt", "nope=on",
                                   "mydir"};
  CHECK(parse(args).is<ParseFailure>());
}

TEST_CASE("Parse profile flag") {
  const std::string_view args[] = {"alcy", "build", "--profile", "fast",
                                   "mydir"};
  const CliConfig config = parse_ok(args);
  CHECK(config.subcommand == Subcommand::Build);
  CHECK(config.profile == "fast");
  CHECK(config.profile_given);
  CHECK(!config.release);
}

TEST_CASE("Parse materializes deps and profile argument origins") {
  const std::string_view deps_args[] = {
      "alcy",          "compile",          "--deps",
      "alcy/std/core", "--deps=acme/json", "main.al"};
  const CliConfig deps_config = parse_ok(deps_args);
  CHECK(deps_config.deps.size() == 2);
  CHECK(deps_config.provenance.deps_origins.size() == 2);
  if (deps_config.provenance.deps_origins.size() == 2) {
    const diag::Origin& first = deps_config.provenance.deps_origins[0];
    CHECK(first.kind == diag::OriginKind::Argument);
    CHECK(first.storage.argument.argv_index == 2);
    CHECK(first.storage.argument.value_index == 3);
    CHECK(first.storage.argument.token == "--deps");
    CHECK(first.storage.argument.value == "alcy/std/core");
    const diag::Origin& second = deps_config.provenance.deps_origins[1];
    CHECK(second.storage.argument.argv_index == 4);
    CHECK(second.storage.argument.value_index == 4);
    CHECK(second.storage.argument.token == "--deps=acme/json");
    CHECK(second.storage.argument.value == "acme/json");
  }
  const std::string_view profile_args[] = {"alcy", "build", "--profile", "fast",
                                           "mydir"};
  const CliConfig profile_config = parse_ok(profile_args);
  CHECK(profile_config.provenance.profile_origin.has_value());
  if (profile_config.provenance.profile_origin.has_value()) {
    const diag::ArgumentOrigin& origin =
        profile_config.provenance.profile_origin->storage.argument;
    CHECK(origin.argv_index == 2);
    CHECK(origin.value_index == 3);
    CHECK(origin.token == "--profile");
    CHECK(origin.value == "fast");
  }
}

TEST_CASE("Parse without a profile flag means the default") {
  const std::string_view args[] = {"alcy", "build", "mydir"};
  const CliConfig config = parse_ok(args);
  CHECK(config.profile == pipeline::DEFAULT_PROFILE_NAME);
  CHECK(!config.profile_given);
  CHECK(!config.release);
}

TEST_CASE("Parse release as the release profile") {
  const std::string_view args[] = {"alcy", "compile", "--release", "main.al"};
  const CliConfig config = parse_ok(args);
  CHECK(config.profile == "release");
  CHECK(config.release);
  CHECK(!config.profile_given);
}

TEST_CASE("Parse on-panic as a behavior override") {
  const std::string_view args[] = {"alcy", "build", "--on-panic", "backtrace",
                                   "mydir"};
  const CliConfig config = parse_ok(args);
  CHECK(config.on_panic == pkg::OnPanic::Backtrace);
  CHECK(config.profile == pipeline::DEFAULT_PROFILE_NAME);
}

TEST_CASE("Parse without on-panic leaves the profile standing") {
  const std::string_view args[] = {"alcy", "build", "mydir"};
  const CliConfig config = parse_ok(args);
  CHECK(!config.on_panic.has_value());
}

TEST_CASE("Parse compile standard library flags") {
  const std::string_view args[] = {"alcy",
                                   "compile",
                                   "--no-std",
                                   "--deps",
                                   "alcy/std/core",
                                   "--deps",
                                   "acme/json = { version = \"1\" }",
                                   "main.al"};
  const CliConfig config = parse_ok(args);
  CHECK(config.subcommand == Subcommand::Compile);
  CHECK(config.no_std);
  CHECK(config.deps.size() == 2);
  if (config.deps.size() != 2) {
    return;
  }
  CHECK(config.deps[0] == "alcy/std/core");
  CHECK(config.deps[1] == "acme/json = { version = \"1\" }");
}

TEST_CASE("Parse new project flag") {
  const std::string_view args[] = {"alcy", "new", "--project", "acme/tools",
                                   "my-tools"};
  const CliConfig config = parse_ok(args);
  CHECK(config.subcommand == Subcommand::New);
  CHECK(config.project == "acme/tools");
  CHECK(config.input == "my-tools");
}

TEST_CASE("Parse build output flag") {
  const std::string_view args[] = {"alcy", "build", "-o", "main.o"};
  const CliConfig config = parse_ok(args);
  CHECK(config.subcommand == Subcommand::Build);
  CHECK(config.output == "main.o");
}

TEST_CASE("Parse the target and backend") {
  const std::string_view args[] = {"alcy", "compile", "main.al",
                                   "--target=wasm32-unknown-emscripten",
                                   "--backend=direct"};
  const CliConfig config = parse_ok(args);
  CHECK(config.subcommand == Subcommand::Compile);
  CHECK(config.target.triple == "wasm32-unknown-emscripten");
  CHECK(config.target.width == ir::PointerWidth::W32);
  CHECK(config.target.is_wasm());
  CHECK(config.backend == codegen::Backend::Direct);
}

TEST_CASE("Parse the native direct backend") {
  const std::string_view args[] = {"alcy", "compile", "main.al",
                                   "--backend=direct"};
  const CliConfig config = parse_ok(args);
  CHECK(config.backend == codegen::Backend::Direct);
}

TEST_CASE("Parse rejects an unknown target") {
  const std::string_view args[] = {"alcy", "build", "--target=bogus", "dir"};
  const ParseOutcome outcome = parse(args);
  CHECK(!outcome.is<CliConfig>());
}

TEST_CASE("Parse build linker flag") {
  const std::string_view args[] = {"alcy", "build", "--linker", "clang++"};
  const CliConfig config = parse_ok(args);
  CHECK(config.subcommand == Subcommand::Build);
  CHECK(config.linker == "clang++");
}

TEST_CASE("Parse repeated link arguments") {
  const std::string_view args[] = {"alcy", "build", "--link-args=-lm",
                                   "--link-args=-pthread", "mydir"};
  const CliConfig config = parse_ok(args);
  CHECK(config.link_args.size() == 2);
  if (config.link_args.size() != 2) {
    return;
  }
  CHECK(config.link_args[0] == "-lm");
  CHECK(config.link_args[1] == "-pthread");
}

TEST_CASE("Parse emit modes") {
  const std::string_view exe[] = {"alcy", "build", "--emit=executable"};
  CHECK(parse_ok(exe).emit == pipeline::EmitMode::Executable);
  const std::string_view obj[] = {"alcy", "build", "--emit=object"};
  CHECK(parse_ok(obj).emit == pipeline::EmitMode::Object);
  const std::string_view asm_mode[] = {"alcy", "build", "--emit=asm"};
  CHECK(parse_ok(asm_mode).emit == pipeline::EmitMode::Asm);
  const std::string_view llvm[] = {"alcy", "build", "--emit=llvm-ir"};
  CHECK(parse_ok(llvm).emit == pipeline::EmitMode::LlvmIr);
  const std::string_view bc[] = {"alcy", "build", "--emit=llvm-bc"};
  CHECK(parse_ok(bc).emit == pipeline::EmitMode::LlvmBitcode);
  // `ir` names Alcy's own IR, never LLVM's; `llvm-ir` is the LLVM one.
  const std::string_view alcy_ir[] = {"alcy", "build", "--emit=ir"};
  CHECK(parse_ok(alcy_ir).emit == pipeline::EmitMode::Ir);
  CHECK(parse_ok(alcy_ir).emit != pipeline::EmitMode::LlvmIr);
  const std::string_view alcy_ir_bc[] = {"alcy", "build", "--emit=ir-bc"};
  CHECK(parse_ok(alcy_ir_bc).emit == pipeline::EmitMode::IrBinary);
  CHECK(parse_ok(alcy_ir_bc).emit != pipeline::EmitMode::LlvmBitcode);
}

TEST_CASE("Parse the freestanding override in build and compile") {
  const std::string_view build_args[] = {"alcy", "build", "--freestanding"};
  CHECK(parse_ok(build_args).freestanding);
  const std::string_view compile_args[] = {"alcy", "compile", "--freestanding"};
  CHECK(parse_ok(compile_args).freestanding);
  const std::string_view plain[] = {"alcy", "compile"};
  CHECK(!parse_ok(plain).freestanding);
}

TEST_CASE("Parse the assembly syntax in build and compile") {
  const std::string_view intel_build[] = {"alcy", "build", "--emit=asm",
                                          "--x86-asm-syntax=intel"};
  CHECK(parse_ok(intel_build).asm_syntax == codegen::AsmSyntax::Intel);
  const std::string_view intel_compile[] = {"alcy", "compile", "--emit=asm",
                                            "--x86-asm-syntax=intel"};
  CHECK(parse_ok(intel_compile).asm_syntax == codegen::AsmSyntax::Intel);
  const std::string_view plain[] = {"alcy", "compile", "--emit=asm"};
  CHECK(parse_ok(plain).asm_syntax == codegen::AsmSyntax::Att);
  // The flag names a dialect only x86 has: the old spelling reads as
  // the unknown flag it now is, rather than silently meaning this one.
  const std::string_view retired[] = {"alcy", "build", "--asm-syntax=intel"};
  CHECK(parse(retired).is<ParseFailure>());
}

TEST_CASE("Parse rejects an unknown emit spelling") {
  const std::string_view exe[] = {"alcy", "build", "--emit=exe"};
  CHECK(parse(exe).is<ParseFailure>());
  const std::string_view bitcode[] = {"alcy", "build", "--emit=bitcode"};
  CHECK(parse(bitcode).is<ParseFailure>());
}

TEST_CASE("Parse build defaults") {
  const std::string_view args[] = {"alcy", "build"};
  const CliConfig config = parse_ok(args);
  CHECK(config.subcommand == Subcommand::Build);
  CHECK(!config.release);
  CHECK(config.input.empty());
}

TEST_CASE("Parse other subcommands") {
  const std::string_view run[] = {"alcy", "run"};
  const std::string_view created[] = {"alcy", "new", "mypkg"};
  const std::string_view init[] = {"alcy", "init", "existing"};
  const std::string_view check[] = {"alcy", "check"};
  const std::string_view compile[] = {"alcy", "compile", "main.al"};
  CHECK(parse_ok(run).subcommand == Subcommand::Run);
  CHECK(parse_ok(created).subcommand == Subcommand::New);
  CHECK(parse_ok(created).input == "mypkg");
  CHECK(parse_ok(init).subcommand == Subcommand::Init);
  CHECK(parse_ok(init).input == "existing");
  CHECK(parse_ok(check).subcommand == Subcommand::Check);
  CHECK(parse_ok(compile).subcommand == Subcommand::Compile);
  CHECK(parse_ok(compile).input == "main.al");
}

TEST_CASE("Parse new and init VCS option") {
  const std::string_view dflt[] = {"alcy", "new", "mypkg"};
  const std::string_view none[] = {"alcy", "init", "existing", "--vcs=none"};
  const std::string_view git[] = {"alcy", "new", "mypkg", "--vcs=git"};
  const std::string_view bad[] = {"alcy", "new", "mypkg", "--vcs=hg"};
  CHECK(parse_ok(dflt).vcs == pipeline::Vcs::Git);
  CHECK(parse_ok(none).vcs == pipeline::Vcs::None);
  CHECK(parse_ok(git).vcs == pipeline::Vcs::Git);
  CHECK(!parse(bad).is<CliConfig>());
}

TEST_CASE("Parse compile flags") {
  const std::string_view args[] = {"alcy",          "compile", "main.al",
                                   "--release",     "-o",      "main.o",
                                   "--emit=object", "--stdin"};
  const CliConfig config = parse_ok(args);
  CHECK(config.subcommand == Subcommand::Compile);
  CHECK(config.release);
  CHECK(config.output == "main.o");
  CHECK(config.emit == pipeline::EmitMode::Object);
  CHECK(config.stdin_source);
}

TEST_CASE("Parse check mod filter") {
  const std::string_view args[] = {"alcy", "check", ".",       "--mod",
                                   "main", "--mod", "utils/io"};
  const CliConfig config = parse_ok(args);
  CHECK(config.subcommand == Subcommand::Check);
  CHECK(config.mods.size() == 2);
  CHECK(config.mods[0] == "main");
  CHECK(config.mods[1] == "utils/io");
}

TEST_CASE("Parse run forwards trailing positionals") {
  const std::string_view args[] = {"alcy", "run", ".", "hello", "world"};
  const CliConfig config = parse_ok(args);
  CHECK(config.subcommand == Subcommand::Run);
  CHECK(config.input == ".");
  CHECK(config.program_args.size() == 2);
  CHECK(config.program_args[0] == "hello");
  CHECK(config.program_args[1] == "world");
}

TEST_CASE("Parse build, check, and lint take directory roots") {
  const std::string_view check[] = {"alcy", "check", "pkg-a", "pkg-b", "pkg-c"};
  const CliConfig checked = parse_ok(check);
  CHECK(checked.input == "pkg-a");
  CHECK(checked.extra_roots.size() == 2);
  CHECK(checked.extra_roots[0] == "pkg-b");
  CHECK(checked.extra_roots[1] == "pkg-c");
  CHECK(checked.program_args.empty());

  const std::string_view build[] = {"alcy", "build", "pkg-a", "pkg-b"};
  const CliConfig built = parse_ok(build);
  CHECK(built.roots().size() == 2);

  const std::string_view lint[] = {"alcy", "lint", "pkg-a"};
  const CliConfig linted = parse_ok(lint);
  CHECK(linted.extra_roots.empty());

  // A source file is not a root for any of them.
  const std::string_view file[] = {"alcy", "check", "pkg-a", "main.al"};
  CHECK(!parse(file).is<CliConfig>());
}

TEST_CASE("Parse global flags around subcommands") {
  const std::string_view before[] = {"alcy", "--color=never", "build"};
  const CliConfig before_config = parse_ok(before);
  CHECK(before_config.color_mode == term::ColorMode::Never);
  CHECK(before_config.subcommand == Subcommand::Build);

  const std::string_view after[] = {"alcy", "build", "--color=never"};
  const CliConfig after_config = parse_ok(after);
  CHECK(after_config.color_mode == term::ColorMode::Never);
  CHECK(after_config.subcommand == Subcommand::Build);
}

TEST_CASE("Parse timings flag") {
  const std::string_view args[] = {"alcy", "-t", "build"};
  const CliConfig config = parse_ok(args);
  CHECK(config.timings);
  CHECK_FALSE(config.timings_full);
  CHECK(config.time_trace.empty());
  CHECK(config.subcommand == Subcommand::Build);
}

TEST_CASE("Parse timings with an explicit value") {
  const std::string_view bare[] = {"alcy", "--timings", "build"};
  const CliConfig brief = parse_ok(bare);
  CHECK(brief.timings);
  CHECK_FALSE(brief.timings_full);
  CHECK(brief.time_trace.empty());

  const std::string_view full[] = {"alcy", "--timings=full", "build"};
  const CliConfig full_config = parse_ok(full);
  CHECK(full_config.timings);
  CHECK(full_config.timings_full);

  const std::string_view explicit_brief[] = {"alcy", "--timings=brief",
                                             "build"};
  const CliConfig brief_config = parse_ok(explicit_brief);
  CHECK(brief_config.timings);
  CHECK_FALSE(brief_config.timings_full);

  const std::string_view short_full[] = {"alcy", "-t=full", "build"};
  const CliConfig short_config = parse_ok(short_full);
  CHECK(short_config.timings_full);

  // A bare --timings never eats the next argument.
  const std::string_view positional[] = {"alcy", "build", "--timings", "mydir"};
  const CliConfig trailing = parse_ok(positional);
  CHECK(trailing.timings);
  CHECK(trailing.input == "mydir");
}

TEST_CASE("Parse time-trace takes a path") {
  const std::string_view separate[] = {"alcy", "build", "--time-trace",
                                       "trace.json", "mydir"};
  const CliConfig separated = parse_ok(separate);
  CHECK(separated.time_trace == "trace.json");
  CHECK_FALSE(separated.timings);
  CHECK(separated.input == "mydir");

  const std::string_view attached[] = {"alcy", "build",
                                       "--time-trace=trace.json", "mydir"};
  const CliConfig attached_config = parse_ok(attached);
  CHECK(attached_config.time_trace == "trace.json");
  CHECK_FALSE(attached_config.timings);
  CHECK(attached_config.input == "mydir");
}

TEST_CASE("Parse timings with an unknown value is rejected") {
  const std::string_view bogus[] = {"alcy", "--timings=verbose", "build"};
  CHECK(parse(bogus).is<ParseFailure>());
}

TEST_CASE("Parse time-trace with no path is rejected") {
  const std::string_view missing[] = {"alcy", "build", "--time-trace"};
  CHECK(parse(missing).is<ParseFailure>());

  const std::string_view empty[] = {"alcy", "build", "--time-trace="};
  CHECK(parse(empty).is<ParseFailure>());
}

TEST_CASE("Parse bare invocation has no subcommand") {
  const std::string_view args[] = {"alcy"};
  CHECK(parse(args).is<NoSubcommand>());
}

TEST_CASE("Parse unknown subcommand keeps its name") {
  const std::string_view args[] = {"alcy", "frobnicate"};
  ParseOutcome outcome = parse(args);
  CHECK(outcome.is<UnknownSubcommand>());
  if (outcome.is<UnknownSubcommand>()) {
    CHECK(std::move(outcome).get<UnknownSubcommand>().name == "frobnicate");
  }
}

TEST_CASE("Parse unknown subcommand suggests the closest one") {
  const std::string_view close[] = {"alcy", "buid"};
  ParseOutcome outcome = parse(close);
  CHECK(outcome.is<UnknownSubcommand>());
  if (outcome.is<UnknownSubcommand>()) {
    CHECK(std::move(outcome).get<UnknownSubcommand>().suggestion == "build");
  }

  const std::string_view far[] = {"alcy", "frobnicate"};
  ParseOutcome missed = parse(far);
  CHECK(missed.is<UnknownSubcommand>());
  if (missed.is<UnknownSubcommand>()) {
    CHECK(std::move(missed).get<UnknownSubcommand>().suggestion.empty());
  }
}

TEST_CASE("Parse unknown flags") {
  const std::string_view args[] = {"alcy", "build", "--frobnicator"};
  ParseOutcome outcome = parse(args);
  CHECK(outcome.is<ParseFailure>());
  if (outcome.is<ParseFailure>()) {
    CHECK(!std::move(outcome).get<ParseFailure>().errors.empty());
  }
}

TEST_CASE("Parse unknown flag suggests the closest one") {
  const std::string_view args[] = {"alcy", "build", "--outpu"};
  ParseOutcome outcome = parse(args);
  CHECK(outcome.is<ParseFailure>());
  if (outcome.is<ParseFailure>()) {
    const ParseFailure& failure = outcome.get<ParseFailure>();
    CHECK(failure.suggestions.size() == 1);
    if (!failure.suggestions.empty()) {
      CHECK(failure.suggestions[0].error_index == 0);
      CHECK(failure.suggestions[0].flag == "output");
    }
  }

  const std::string_view far[] = {"alcy", "build", "--frobnicator"};
  ParseOutcome missed = parse(far);
  CHECK(missed.is<ParseFailure>());
  if (missed.is<ParseFailure>()) {
    CHECK(std::move(missed).get<ParseFailure>().suggestions.empty());
  }
}

TEST_CASE("Parse help and version requests") {
  const std::string_view help[] = {"alcy", "--help"};
  const std::string_view sub_help[] = {"alcy", "build", "--help"};
  const std::string_view version[] = {"alcy", "--version"};
  CHECK(parse(help).is<HelpRequested>());
  CHECK(parse(sub_help).is<HelpRequested>());
  CHECK(parse(version).is<VersionRequested>());
}

TEST_CASE("The root version names the build") {
  arg::Parser parser = build_parser();
  const std::string_view version = parser.root_command().version();
  CHECK(!version.empty());
  // The generator emits the value in one line, so no escape may leak in.
  CHECK(version.find('\\') == std::string_view::npos);
  CHECK(version.find('\n') == std::string_view::npos);
  // A build with git metadata names the commit in parentheses; one
  // without ends at the snapshot marker.
  const auto open = version.find('(');
  if (open == std::string_view::npos) {
    CHECK(version.ends_with("-snapshot"));
  } else {
    CHECK(open > 0);
    CHECK(version.ends_with(')'));
  }
}

TEST_CASE("Parse lint run-mode flags") {
  const std::string_view args[] = {"alcy", "lint", "--deny-warnings",
                                   "--no-borrow-checks"};
  const CliConfig config = parse_ok(args);
  CHECK(config.subcommand == Subcommand::Lint);
  CHECK(config.lint_deny_warnings);
  CHECK(config.lint_no_borrow_checks);
}

TEST_CASE("Parse lint list-rules") {
  const std::string_view args[] = {"alcy", "lint", "--list-rules"};
  const CliConfig config = parse_ok(args);
  CHECK(config.subcommand == Subcommand::Lint);
  CHECK(config.lint_list_rules);
}

TEST_CASE("Parse lint level overrides") {
  const std::string_view args[] = {
      "alcy",    "lint", "--deny", "unused-variable",
      "--allow", "all",  "--warn", "dead-code"};
  const CliConfig config = parse_ok(args);
  CHECK(config.subcommand == Subcommand::Lint);
  CHECK(config.lint_deny.size() == 1);
  CHECK(config.lint_allow.size() == 1);
  CHECK(config.lint_warn.size() == 1);
  if (!config.lint_deny.empty()) {
    CHECK(config.lint_deny[0] == "unused-variable");
  }
  if (!config.lint_allow.empty()) {
    CHECK(config.lint_allow[0] == "all");
  }
  if (!config.lint_warn.empty()) {
    CHECK(config.lint_warn[0] == "dead-code");
  }
}

TEST_CASE("Parse fmt run-mode flags") {
  const std::string_view args[] = {"alcy",   "fmt",     "--check",
                                   "--diff", "--stdin", "--stdout"};
  const CliConfig config = parse_ok(args);
  CHECK(config.subcommand == Subcommand::Fmt);
  CHECK(config.fmt_check);
  CHECK(config.fmt_diff);
  CHECK(config.fmt_stdin);
  CHECK(config.fmt_stdout);
}

TEST_CASE("Parse fmt exclude suffixes") {
  const std::string_view args[] = {"alcy", "fmt",       "--exclude",
                                   "gen/", "--exclude", "vendor.al"};
  const CliConfig config = parse_ok(args);
  CHECK(config.subcommand == Subcommand::Fmt);
  CHECK(config.fmt_exclude.size() == 2);
  if (config.fmt_exclude.size() == 2) {
    CHECK(config.fmt_exclude[0] == "gen/");
    CHECK(config.fmt_exclude[1] == "vendor.al");
  }
}

TEST_CASE("Parse argv overload") {
  const char* argv[] = {"alcy", "build", "--release", "mydir"};
  arg::Parser parser = build_parser();
  ParseOutcome outcome = parse_args(parser, 4, argv);
  CHECK(outcome.is<CliConfig>());
  if (outcome.is<CliConfig>()) {
    const CliConfig config = outcome.get<CliConfig>();
    CHECK(config.subcommand == Subcommand::Build);
    CHECK(config.release);
    CHECK(config.input == "mydir");
  }
}

TEST_CASE("Only the target flags override their choice list in help") {
  // A value name hides the list of accepted spellings, so only the
  // target flag - whose list is long - takes the trade, in every
  // subcommand that takes it. Any other override is a mistake: the
  // help would hide values the parser accepts for no reason.
  const auto count_overrides = [](const arg::Command& root, usize& overrides) {
    std::vector<const arg::Command*> pending{&root};
    while (!pending.empty()) {
      const arg::Command* command = pending.back();
      pending.pop_back();
      for (const arg::Arg& argument : command->args()) {
        if (argument.choices().empty() || argument.value_name().empty()) {
          continue;
        }
        if (argument.long_name() != "target") {
          return false;
        }
        ++overrides;
      }
      for (const arg::Command& sub : command->subcommands()) {
        pending.push_back(&sub);
      }
    }
    return true;
  };
  arg::Parser parser = build_parser();
  usize overrides = 0;
  CHECK(count_overrides(parser.root_command(), overrides));
  CHECK(overrides == 6);
}

}  // namespace cli
