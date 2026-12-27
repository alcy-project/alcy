// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "cli/cli_main.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/process_memory.h"
#include "cli/build_command.h"
#include "cli/check_command.h"
#include "cli/clean_command.h"
#include "cli/cli_config.h"
#include "cli/compile_command.h"
#include "cli/completion.h"
#include "cli/fmt_command.h"
#include "cli/init_command.h"
#include "cli/init_handler.h"
#include "cli/lint_command.h"
#include "cli/logger.h"
#include "cli/lsp_command.h"
#include "cli/new_command.h"
#include "cli/output.h"
#include "cli/parse_args.h"
#include "cli/parse_output.h"
#include "cli/result_code.h"
#include "cli/run_command.h"
#include "cli/test_command.h"
#include "cli/validate.h"
#include "cli/version.h"
#include "codegen/backend.h"
#include "config/build_config.h"
#include "debug/fatal.h"
#include "diag/bag.h"
#include "diag/diagnostic.h"
#include "fmt/format.h"
#include "fpag/arg/parser.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/io/io_util.h"
#include "i18n/language.h"
#include "i18n/messages.h"
#include "opt/features.h"
#include "pipeline/artifact.h"
#include "pipeline/emit_mode.h"
#include "pipeline/pipeline_context.h"
#include "pipeline/profile.h"
#include "pkg/profile.h"

#if BUILD_FLAG(IS_OS_WIN)
#include <direct.h>
#else
#include <unistd.h>
#endif

namespace cli {

namespace {

// Enters the named directory, the way a leading `cd` on the command
// would. False when the platform refuses.
bool enter_directory(std::string_view path) {
#if BUILD_FLAG(IS_OS_WIN)
  return ::_chdir(std::string(path).c_str()) == 0;
#else
  return ::chdir(std::string(path).c_str()) == 0;
#endif
}

i32 dispatch(const CliConfig& config,
             pipeline::PipelineContext& ctx,
             Envelope& envelope) {
  switch (config.subcommand) {
    case Subcommand::Build:
      return result_code(run_build(config, ctx, envelope));
    case Subcommand::Compile:
      return result_code(run_compile(config, ctx, envelope));
    case Subcommand::Run: return run_run(config, ctx, envelope);
    case Subcommand::New: return result_code(run_new(config, ctx, envelope));
    case Subcommand::Init: return result_code(run_init(config, ctx, envelope));
    case Subcommand::Clean:
      return result_code(run_clean(config, ctx, envelope));
    case Subcommand::Check:
      return result_code(run_check(config, ctx, envelope));
    case Subcommand::Test: return run_test(config, ctx, envelope);
    case Subcommand::Fmt: return result_code(run_fmt(config, ctx, envelope));
    case Subcommand::Lint: return result_code(run_lint(config, ctx, envelope));
    case Subcommand::Lsp: return run_lsp(config, ctx, envelope);
    case Subcommand::Completion: break;
    case Subcommand::None: break;
  }
  // parse_args maps a missing subcommand to NoSubcommand/UnknownSubcommand,
  // so only interruption outcomes carry Subcommand::None here. The
  // completion verb never reaches dispatch: cli_main answers it before
  // the pipeline is built.
  UNREACHABLE();
}

// The verb as spelled on the command line, which is also what the
// envelope reports as its command.
std::string_view command_name(Subcommand subcommand) {
  switch (subcommand) {
    case Subcommand::Build: return "build";
    case Subcommand::Compile: return "compile";
    case Subcommand::Run: return "run";
    case Subcommand::New: return "new";
    case Subcommand::Init: return "init";
    case Subcommand::Clean: return "clean";
    case Subcommand::Check: return "check";
    case Subcommand::Test: return "test";
    case Subcommand::Fmt: return "fmt";
    case Subcommand::Lint: return "lint";
    case Subcommand::Lsp: return "lsp";
    case Subcommand::Completion: return "completion";
    case Subcommand::None: break;
  }
  UNREACHABLE();
}

std::string_view emit_mode_name(pipeline::EmitMode mode) {
  switch (mode) {
    case pipeline::EmitMode::Executable: return "executable";
    case pipeline::EmitMode::Object: return "object";
    case pipeline::EmitMode::Asm: return "assembly";
    case pipeline::EmitMode::LlvmIr: return "llvm_ir";
    case pipeline::EmitMode::LlvmBitcode: return "llvm_bitcode";
    case pipeline::EmitMode::Ir: return "ir";
    case pipeline::EmitMode::IrBinary: return "ir_binary";
  }
  return "executable";
}

void configure_envelope(Envelope& envelope,
                        const CliConfig& config,
                        const pipeline::PipelineContext* ctx) {
  envelope.path_base = io::current_working_directory();
  envelope.configuration.target =
      ctx == nullptr ? config.target.triple : ctx->target.triple;
  envelope.configuration.backend = ctx == nullptr
                                       ? codegen::backend_name(config.backend)
                                       : codegen::backend_name(ctx->backend);
  envelope.configuration.output_kind = emit_mode_name(config.emit);
  envelope.configuration.profile = config.profile;
  envelope.configuration.linker = config.linker;
  envelope.configuration.output = config.output;
  envelope.timings = config.timings;
  envelope.timings_full = config.timings_full;
}

// Writes the --time-trace document to the path it named. A failure is
// carried by the envelope so text and JSON invocations report it the
// same way. The command's own diagnostics stay in the bag; the trace
// failure joins them as the envelope's one failure.
bool write_time_trace(const CliConfig& config,
                      Envelope& envelope,
                      std::string& failure_text) {
  if (config.time_trace.empty()) {
    return true;
  }
  const std::string trace = render_trace_json(envelope);
  const std::span<const u8> bytes(reinterpret_cast<const u8*>(trace.data()),
                                  trace.size());
  const std::string path(config.time_trace);
  if (io::write_file(bytes, path)) {
    return true;
  }
  envelope.status = Status::Error;
  envelope.outcome = Outcome::Failed;
  failure_text =
      i18n::format<i18n::Key::CliTimeTraceWriteFailed>(config.language, path);
  envelope.failure = diag::message(diag::Severity::Error, failure_text);
  return false;
}

ResultCode run_interruption(const arg::Parser& parser,
                            const ParseOutcome& outcome,
                            ResultCode code,
                            i32 argc,
                            const char* const* argv,
                            i18n::Language language) {
  FdSink out_sink{io::STDOUT_FD};
  FdSink err_sink{io::STDERR_FD};
  const Logger out{&FdSink::write, &out_sink};
  const Logger err{&FdSink::write, &err_sink};
  std::vector<std::string_view> args;
  args.reserve(argc);
  for (i32 i = 0; i < argc; ++i) {
    args.emplace_back(argv[i] == nullptr ? std::string_view{} : argv[i]);
  }
  if ((outcome.is<UnknownSubcommand>() || outcome.is<ParseFailure>()) &&
      scan_json_mode(argc, argv)) {
    out.block(render_outcome_json(parser, outcome, language, args));
    return code;
  }
  const Interruption interruption = render_outcome(
      parser, outcome, scan_color_mode(argc, argv), language, args);
  for (const std::string& error : interruption.errors) {
    err.block(error);
  }
  if (!interruption.text.empty()) {
    out.block(interruption.text);
  }
  return code;
}

}  // namespace

i32 cli_main(i32 argc, char** argv) {
  init_runtime();
  // Measured here so the envelope reports the whole invocation, argument
  // parsing and terminal detection included. The profiler's own clock is
  // wall-clock derived and is not used for it.
  const std::chrono::steady_clock::time_point started =
      std::chrono::steady_clock::now();

  // The help is written before the arguments are parsed, so the language
  // is read off the raw arguments first. A value that names no catalog is
  // the parser's error to report, in the default language.
  const i18n::Language language = scan_language(argc, argv);

  // The completion engine's hook, which the shell scripts call back:
  // the words after this verb are the partial command line, the
  // incomplete last word included. It sits outside the parser so no
  // verb or flag it names can collide with one the user is completing.
  if (argc >= 2 && std::string_view(argv[1]) == "__complete") {
    arg::Parser parser = build_parser(language);
    const std::vector<std::string> words(argv + 2, argv + argc);
    const auto profiles = [&]() -> std::vector<std::string> {
      std::vector<std::string> names;
      pipeline::PipelineContext ctx(language);
      base::Result<pipeline::ManifestProbe, diag::Reported> probe =
          pipeline::require_package_manifest(ctx, ".", false);
      if (probe.is_ok()) {
        base::Result<pkg::Profiles, diag::Reported> loaded =
            pipeline::load_profiles(ctx, std::move(probe).unwrap().root);
        if (loaded.is_ok()) {
          for (const pkg::ProfileTable& table :
               std::move(loaded).unwrap().tables) {
            names.emplace_back(table.name);
          }
        }
      }
      for (const std::string_view builtin : {"debug", "release"}) {
        const bool present =
            std::find(names.begin(), names.end(), builtin) != names.end();
        if (!present) {
          names.emplace_back(builtin);
        }
      }
      std::unordered_set<std::string> seen;
      std::vector<std::string> unique;
      unique.reserve(names.size());
      for (std::string& name : names) {
        if (seen.insert(name).second) {
          unique.push_back(std::move(name));
        }
      }
      return unique;
    };
    std::string candidates;
    for (const std::string& candidate :
         completion_candidates(parser.root_command(), words, profiles)) {
      candidates += candidate;
      candidates.push_back('\n');
    }
    io::write(io::STDOUT_FD, candidates.data(), candidates.size());
    return result_code(ResultCode::Success);
  }

  arg::Parser parser = build_parser(language);
  ParseOutcome outcome = parse_args(parser, argc, argv);

  i32 exit_code = result_code(ResultCode::Success);
  if (const std::optional<ResultCode> code = interruption_exit_code(outcome)) {
    exit_code = result_code(
        run_interruption(parser, outcome, *code, argc, argv, language));
  } else {
    const CliConfig& config = outcome.get<CliConfig>();
    FdSink out_sink{io::STDOUT_FD};
    FdSink err_sink{io::STDERR_FD};
    const Logger out{&FdSink::write, &out_sink};
    const Logger err{&FdSink::write, &err_sink};
    if (config.subcommand == Subcommand::Completion) {
      // A script is text for a shell to source, not a report: it goes
      // to standard output unwrapped, whatever --json or --quiet said.
      const std::string script = completion_script(config.completion_shell);
      io::write(io::STDOUT_FD, script.data(), script.size());
      return result_code(ResultCode::Success);
    }
    if (config.opt_list) {
      std::string features;
      for (const opt::FeatureInfo& info : opt::FEATURES) {
        features +=
            fmt::format("{:<14} debug={:<5} release={:<5} {}\n", info.spelling,
                        info.debug_default, info.release_default, info.help);
      }
      out.block(features);
      return result_code(ResultCode::Success);
    }
    // Validation has already rejected `--json` on a verb that has no
    // result document to report, so the flag and the renderer agree.
    const bool json = config.json;
    // Grammar parsing produced the config; semantic validation runs
    // before dispatch so no command sees a nonsensical field combination.
    base::Result<void, ConfigError> validated = validate_cli_config(config);
    const auto report_failure = [&](const std::string& failure) {
      // A rejected combination is reported as a result rather than a
      // throwaway line, so `--json` covers the failure the same way it
      // covers a build that did not compile. The envelope's diagnostic
      // views this text, so it has to outlive the report.
      Envelope envelope;
      envelope.command = command_name(config.subcommand);
      configure_envelope(envelope, config, nullptr);
      envelope.status = Status::Error;
      envelope.failure = diag::message(diag::Severity::Error, failure);
      envelope.wall_ns = elapsed_ns_since(started);
      envelope.peak_memory_bytes = base::peak_memory_bytes();
      report(out, err, envelope, config.color_mode, config.language, json,
             config.quiet);
    };
    if (validated.is_err()) {
      report_failure(describe_config_error(std::move(validated).unwrap_err(),
                                           config.language));
      exit_code = result_code(ResultCode::ArgParseError);
    } else if (!config.directory.empty() &&
               !enter_directory(config.directory)) {
      // The directory is entered before anything resolves a path: every
      // relative spelling on the command line - the input, the output, a
      // manifest - reads against it, the way a leading `cd` would. A
      // refusal here means the run never started, so the envelope is the
      // whole report.
      report_failure(i18n::format<i18n::Key::CliCannotEnterDirectory>(
          config.language, config.directory));
      exit_code = result_code(ResultCode::ArgParseError);
    } else if (!config.config_dir.empty()) {
      // The config directory is validated before the run, so a typo
      // fails the command instead of a config file inside it silently
      // reading as absent.
      std::vector<std::pair<std::string, bool>> entries;
      if (!io::list_directory(std::string(config.config_dir), entries)) {
        report_failure(i18n::format<i18n::Key::CliConfigDirMissing>(
            config.language, config.config_dir));
        exit_code = result_code(ResultCode::ArgParseError);
      }
    }
    if (exit_code == result_code(ResultCode::Success)) {
      // One context for the invocation: the command fills it and the
      // envelope borrows it, so the bag and the sources it points at are
      // still alive when the report is rendered.
      pipeline::PipelineContext ctx{config.language};
      ctx.jobs = config.jobs;
      ctx.config_dir = config.config_dir;
      ctx.manifest = config.manifest;
      ctx.target = config.target;
      // What a written artifact records about the build that made it:
      // the IR binary's header carries it so a cache can reject a
      // mismatch.
      ctx.version = alcy_version();
      Envelope envelope;
      envelope.command = command_name(config.subcommand);
      exit_code = dispatch(config, ctx, envelope);
      configure_envelope(envelope, config, &ctx);
      envelope.wall_ns = elapsed_ns_since(started);
      envelope.peak_memory_bytes = base::peak_memory_bytes();
      std::string trace_failure;
      if (!write_time_trace(config, envelope, trace_failure) &&
          exit_code == result_code(ResultCode::Success)) {
        exit_code = result_code(ResultCode::TraceFailed);
      }
      report(out, err, envelope, config.color_mode, config.language, json,
             config.quiet);
    }
  }
  return exit_code;
}

}  // namespace cli
