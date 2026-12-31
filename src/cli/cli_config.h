// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "codegen/backend.h"
#include "codegen/target.h"
#include "diag/origin.h"
#include "fpag/arg/parse_error.h"
#include "fpag/base/numeric.h"
#include "fpag/term/color_mode.h"
#include "i18n/language.h"
#include "opt/options.h"
#include "pipeline/emit_mode.h"
#include "pipeline/link_options.h"
#include "pipeline/pipeline_context.h"
#include "pipeline/profile.h"
#include "pipeline/vcs.h"
#include "pkg/profile.h"
#include "pkg/toolchain.h"
#include "testgen/driver.h"

namespace cli {

enum class Subcommand : u8 {
  None,
  Build,
  Completion,
  Compile,
  Run,
  New,
  Init,
  Clean,
  Check,
  Test,
  Fmt,
  Lint,
  Lsp,
};

struct ConfigOrigin {
  usize argument_index = arg::NO_ARGUMENT_INDEX;
  usize value_index = arg::NO_ARGUMENT_INDEX;
};

// Selection metadata is deliberately excluded from semantic config equality.
struct ConfigProvenance {
  ConfigOrigin json;
  ConfigOrigin target;
  ConfigOrigin backend;
  ConfigOrigin profile;
  ConfigOrigin release;
  ConfigOrigin optimize;
  ConfigOrigin opt_level;
  ConfigOrigin linker;
  ConfigOrigin output;
  ConfigOrigin emit;
  ConfigOrigin deps;
  // Every `--deps` occurrence, parallel to `CliConfig::deps`, and the
  // argument origins materialized from them at parse time, when the
  // argv tokens are still at hand.
  std::vector<ConfigOrigin> deps_all;
  std::vector<diag::Origin> deps_origins;
  std::optional<diag::Origin> profile_origin = std::nullopt;
  ConfigOrigin all_targets;
  ConfigOrigin fmt_stdin;

  friend constexpr bool operator==(const ConfigProvenance&,
                                   const ConfigProvenance&) {
    return true;
  }
};

struct CliConfig {
  // `--timings`: print the phase tree under the result line;
  // `timings_full` keeps every phase instead of the pruned tree.
  bool timings = false;
  bool timings_full = false;
  // `--time-trace=<path>`: write the Chrome Trace Event Format document
  // to this file. Empty when no trace file was requested. Borrows argv
  // storage like input.
  std::string_view time_trace = "";
  // Whether phases are recorded at all: timings renders them and
  // --time-trace writes them to a file.
  [[nodiscard]] bool records_trace() const {
    return timings || !time_trace.empty();
  }
  // `--quiet`: the command's own narration - the announce line, the
  // progress lines, the per-test verdicts a passing run produces and
  // the result line - is left unprinted. Diagnostics, an explicitly
  // requested trace, and a failing test's verdict still print.
  bool quiet = false;
  // Presentation preference; cli resolves terminal capability before dispatch.
  term::ColorMode color_mode = term::ColorMode::Auto;
  // Language every message of this invocation is written in. Asked for
  // explicitly and defaulted here: a build must not read a language out
  // of the environment, or the same command line reports different text
  // on different machines.
  i18n::Language language = i18n::Language::EnUs;
  Subcommand subcommand = Subcommand::None;
  // The targets to run over, in the order given (`check` and `build`),
  // or the outputs to clean (`clean`). Empty means the host alone for
  // the run verbs; the order matters to the report.
  std::vector<std::string> target_list;
  // The CPU features the command line names, in the order given. A
  // `-` prefix removes one the manifest declared; the rest add.
  std::vector<std::string> feature_list;
  // `--all-targets`: run over the manifest's `targets`, or the toolchain
  // default set when the manifest declares none.
  bool all_targets = false;
  // `clean --cache`: remove the build cache and keep the artifacts.
  bool clean_cache_only = false;
  // `clean --dry-run`: name what a clean would remove and remove
  // nothing.
  bool clean_dry_run = false;
  // `--allow-unsupported-targets`: downgrade the dependency target
  // contract to a warning and still run the command.
  bool allow_unsupported_targets = false;
  // The build profile this invocation selects: `debug` when nothing
  // named another, and `release` when `--release` did. Borrows argv
  // storage like input.
  std::string_view profile = pipeline::DEFAULT_PROFILE_NAME;
  // Whether `--release` was given. It selects the release profile, and
  // validation refuses it beside an explicit `--profile`.
  bool release = false;
  // Whether `--profile` was named explicitly, which `--release` must
  // not silently stand in for.
  bool profile_given = false;
  // Whether this invocation links without the C runtime. An explicit
  // --freestanding stands even in `compile`, which reads no toolchain
  // file; in a package build it replaces `.alcy/toolchain.toml`'s key.
  bool freestanding = false;
  // Whether the LLVM backend writes split DWARF: a skeleton CU in the
  // object and the full debug info in a `.dwo` beside it.
  bool split_dwarf = false;
  // A panic-behavior override for this invocation; unset keeps what the
  // selected profile says.
  std::optional<pkg::OnPanic> on_panic = std::nullopt;
  // The profile keys an explicit flag overrides on the resolved
  // profile. `--optimize` is the coarse spelling of `--opt-level`
  // (on selects `o2`, off selects `o0`); validation refuses the two
  // together, and `effective_opt_level` resolves the alias.
  std::optional<bool> optimize = std::nullopt;
  std::optional<opt::OptLevel> opt_level = std::nullopt;
  std::optional<pkg::DebugInfoLevel> debug_info = std::nullopt;
  std::optional<bool> overflow_checks = std::nullopt;
  std::optional<bool> asserts = std::nullopt;
  // The sanitizers `--sanitize` named, as a pkg::Sanitizer bitmask;
  // unset means the build runs unsanitized.
  std::optional<u8> sanitize = std::nullopt;
  // Individual optimizer feature overrides, in command-line order. A
  // later occurrence of the same feature wins.
  std::vector<opt::OptOverride> opt_overrides;
  // Print the optimizer feature registry and exit, without compiling.
  bool opt_list = false;
  // Skip the build cache for this invocation: no lookup and no store.
  bool no_cache = false;
  // First positional, read as each subcommand's input (empty when
  // absent; the cli substitutes "."). Borrows argv storage, so a config
  // must not outlive the argument vector it was parsed from.
  std::string_view input;
  // The positional directories after the first that `build`, `check`,
  // and `lint` act on, in the order given. Every other verb leaves it
  // empty (`run` reads those slots as its program arguments). Views
  // borrow argv storage like input.
  std::vector<std::string_view> extra_roots;
  // Every directory root this run names: the first positional, then the
  // repeatable ones, in command-line order. The first element may be
  // empty, which is the working directory spelled the way the pipeline
  // reads it.
  [[nodiscard]] std::vector<std::string_view> roots() const {
    std::vector<std::string_view> all;
    all.reserve(1 + extra_roots.size());
    all.push_back(input);
    all.insert(all.end(), extra_roots.begin(), extra_roots.end());
    return all;
  }
  // The directory the run acts from, named with `-C`. Borrows argv
  // storage like input.
  std::string_view directory;
  // An extra `.alcy/` directory named with `--config-dir`, read before
  // the package's own and any enclosing directory's. Borrows argv
  // storage like input.
  std::string_view config_dir;
  // The file the goal package's manifest is read from, named with
  // `--manifest`. Borrows argv storage like input.
  std::string_view manifest;
  // Where the output goes (empty selects a path beside the input, or the
  // package's out/ directory). Borrows argv storage like input.
  std::string_view output;
  // What the build writes. Defaults to an executable, so the name says
  // which one only when it is not the default.
  pipeline::EmitMode emit = pipeline::EmitMode::Executable;
  // Which backend writes the machine code. None means the command named
  // none, and the pipeline picks the first backend that can write for the
  // chosen target.
  codegen::Backend backend = codegen::Backend::None;
  // The spelling of an assembly output. Only --emit=asm reads it.
  codegen::AsmSyntax asm_syntax = codegen::AsmSyntax::Att;
  // Modules a run is scoped to, from repeatable --mod; empty means the
  // whole package. The names follow [modules]' spelling.
  std::vector<std::string> mods;
  // The shell `alcy completion` writes its script for.
  std::string completion_shell;
  // The machine to build for, from --target; the host when unnamed.
  codegen::Target target = codegen::host_target();
  // Compile the program on standard input rather than a file. The name it
  // is reported under is <stdin>, since a pipe carries no file behind it.
  bool stdin_source = false;
  // System linker driver for executable builds (empty selects the default
  // toolchain driver). Borrows argv storage like input.
  std::string_view linker;
  // Arguments handed to that driver, in `--link-args` order: one flag per
  // argument, so nothing has to be split or quoted. Replaces the file's
  // own list when given. Views borrow argv storage like input.
  std::vector<std::string_view> link_args;
  // Trailing positionals after the input, passed to the program by
  // `run`. Views borrow argv storage like input.
  std::vector<std::string_view> program_args;
  // `compile` starts with no standard library: nothing is staged unless
  // `--deps` names it. Views borrow argv storage like input.
  bool no_std = false;
  // `compile` dependencies on top of the default project, in `--deps`
  // fragment form (`alcy/std/core`, or `name = { ... }`). Views borrow
  // argv storage like input.
  std::vector<std::string_view> deps;
  // The namespace head a dependency binds under, overriding the
  // dependency table's `as`: `--alias "alcy/std/*=stdlib"`. Views
  // borrow argv storage like input.
  std::vector<std::string> alias_list;
  // fmt was asked to report the files whose layout would change rather
  // than write them.
  bool fmt_check = false;
  // lint was asked to apply the repairs a rule is sure of, then report
  // what remains.
  bool lint_fix = false;
  // lint was asked to print the rule table and stop. It needs no
  // target: the registry is the answer.
  bool lint_list_rules = false;
  // lint was asked to fail on a warning. It promotes the findings that
  // fire and does not turn on a rule the config silenced.
  bool lint_deny_warnings = false;
  // lint was asked to skip the lowering and borrow tail, the fast edit
  // loop. It is the command-line spelling of borrow-checks = false.
  bool lint_no_borrow_checks = false;
  // Command-line level overrides for lint, in the order the flags were
  // given within each kind. They edit the resolved table after the file
  // is read, so a flag wins over lint.toml; deny beats warn beats allow
  // when one rule is named more than once. A name is a rule id or
  // `all`. Views borrow argv storage like input.
  std::vector<std::string_view> lint_allow;
  std::vector<std::string_view> lint_warn;
  std::vector<std::string_view> lint_deny;
  // The transport `alcy lsp` listens on. Standard streams remain the
  // default; TCP accepts one loopback connection.
  enum class LspTransport : u8 { Stdio, Tcp };
  LspTransport lsp_transport = LspTransport::Stdio;
  std::string_view lsp_host = "127.0.0.1";
  std::string_view lsp_port = "";
  // The files fmt was pointed at, in command-line order. Empty reads
  // standard input and writes standard output unless package discovery
  // applies. Views borrow argv storage like input.
  std::vector<std::string_view> fmt_files;
  // fmt was asked to read the program from standard input.
  bool fmt_stdin = false;
  // fmt was asked to write its result to standard output even for a file.
  bool fmt_stdout = false;
  // fmt was asked to show a unified diff rather than write.
  bool fmt_diff = false;
  // Glob-like path suffixes fmt skips during package discovery or when
  // handling an explicit list. Views borrow argv storage like input.
  std::vector<std::string_view> fmt_exclude;
  // Which ignore file `new` and `init` write. Defaults to git because
  // that is the version control most packages are kept in, and the
  // choice only selects a file: no repository is created either way.
  pipeline::Vcs vcs = pipeline::Vcs::Git;
  // `--project` for `new` and `init`: `<name>` or `<owner>/<name>`
  // scaffolds a project, and an empty value scaffolds a package (which
  // joins an enclosing project when one is found). Borrows argv storage
  // like input.
  std::string_view project = "";
  // `--full` on `new` / `init`: write every configurable key and the
  // package's `.alcy/` files instead of the short starter scaffold.
  bool full = false;
  ConfigProvenance provenance = {};
  // Emit the result as one JSON document on standard output instead of
  // the text report, for an editor or another tool reading it.
  bool json = false;
  // The text a test run keeps tests by: empty keeps every one of them,
  // and any other value keeps the tests whose report name contains it.
  // Borrows argv storage like input.
  std::string_view test_filter = "";
  // test was asked to print the selected tests and run none of them.
  bool test_list = false;
  // test was asked to build the program the tests became and stop before
  // executing it.
  bool test_no_run = false;
  // How a run executes the tests: a process of its own for each, or one
  // process for all of them.
  testgen::Execution test_execution = testgen::Execution::MultiProcess;
  // How many threads may read the source at once. Zero means the command
  // line did not say, which the pipeline answers with one.
  u32 jobs = 0;

  constexpr bool operator==(const CliConfig&) const = default;
};

// Whether the target is a Linux triple the freestanding ELF entry can
// serve: a test binary linked the kernel-only way starts on these, its
// entry reading argc and argv off the initial stack. `alcy test` lets a
// `--freestanding` choice stand on these triples and refuses it
// elsewhere; everywhere else, the package's `freestanding` choice stands
// alone.
bool freestanding_elf_runnable(std::string_view triple);

// The optimization level this invocation asks for: `--opt-level` when
// given, else the `--optimize` alias read as a level (`on` is `o2`,
// the release built-in's level; `off` is `o0`), else nothing, which
// leaves the selected profile's level standing.
std::optional<opt::OptLevel> effective_opt_level(const CliConfig& config);

// What the link step gets for this invocation: the goal package's
// toolchain file, overridden wherever the command named something. An
// absent file is an empty Toolchain, which is what a command that reads
// no file passes.
pipeline::LinkOptions resolve_link_options(const CliConfig& config,
                                           const pkg::Toolchain& tool,
                                           std::string_view target = "");

// Records the resolved profile on the context in the `when` gate's
// spellings, before anything parses under it.
void apply_profile_facts(pipeline::PipelineContext& ctx,
                         const pipeline::BuildProfile& profile);

// Sets the backend this invocation uses: the one --backend named, the one
// the profile requests (falling back with a warning when it cannot serve
// the target and output kind), or the automatic selection for the target,
// output kind, and optimization setting. The Alcy IR modes need no
// backend and leave it None. Runs once the profile is resolved.
void resolve_backend_options(const CliConfig& config,
                             pipeline::PipelineContext& ctx,
                             const pipeline::BuildProfile& profile);

}  // namespace cli
