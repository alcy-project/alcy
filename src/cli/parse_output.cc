// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "cli/parse_output.h"

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cli/cli_config.h"
#include "cli/output.h"
#include "cli/parse_args.h"
#include "cli/result_code.h"
#include "cli/usage.h"
#include "debug/fatal.h"
#include "diag/bag.h"
#include "diag/builder.h"
#include "diag/diagnostic.h"
#include "diag/origin.h"
#include "diag/render.h"
#include "fmt/format.h"
#include "fpag/arg/parser.h"
#include "fpag/arg/version_formatter.h"
#include "fpag/base/numeric.h"
#include "fpag/io/io_util.h"
#include "fpag/mem/arena.h"
#include "fpag/term/color_mode.h"
#include "fpag/term/color_style.h"
#include "fpag/term/console.h"
#include "i18n/language.h"
#include "i18n/messages.h"

namespace cli {

namespace {

std::vector<std::string_view> arguments(i32 argc, const char* const* argv) {
  std::vector<std::string_view> args;
  if (argv == nullptr) {
    return args;
  }
  args.reserve(argc);
  for (i32 i = 0; i < argc; ++i) {
    args.emplace_back(argv[i] == nullptr ? std::string_view{} : argv[i]);
  }
  return args;
}

void attach_origin(diag::DiagnosticBuilder& builder,
                   const arg::ParseError& error,
                   std::span<const std::string_view> args) {
  if (error.argument_index == arg::NO_ARGUMENT_INDEX) {
    return;
  }
  diag::Origin origin = diag::argument_origin(error.argument_index,
                                               error.context);
  diag::ArgumentOrigin& argument = origin.storage.argument;
  argument.value_index = error.value_index;
  argument.has_name = !error.context.empty();
  argument.name = error.context;
  argument.has_value = !error.value.empty();
  argument.value = error.value;
  if (error.argument_index < args.size()) {
    argument.token = args[error.argument_index];
  }
  builder.primary(origin);
}

void append_parse_error(diag::DiagBag& bag,
                        const arg::ParseError& error,
                        std::string message,
                        std::span<const std::string_view> args,
                        std::string_view suggestion) {
  diag::DiagnosticBuilder builder =
      bag.build_message(diag::Severity::Error, message);
  attach_origin(builder, error, args);
  if (!suggestion.empty()) {
    builder.help<i18n::Key::CliDidYouMeanSuggestion>(suggestion);
  }
  (void)builder.emit();
}

std::string parse_flag_suggestion(usize index,
                                  std::span<const FlagSuggestion> suggestions) {
  for (const FlagSuggestion& suggestion : suggestions) {
    if (suggestion.error_index == index) {
      return fmt::format("--{}", suggestion.flag);
    }
  }
  return "";
}

void append_outcome_diagnostics(diag::DiagBag& bag,
                                const arg::Parser& parser,
                                const ParseOutcome& outcome,
                                std::span<const std::string_view> args) {
  const i18n::Language language = bag.language();
  if (outcome.is<UnknownSubcommand>()) {
    const UnknownSubcommand& unknown = outcome.get<UnknownSubcommand>();
    diag::DiagnosticBuilder builder = bag.build_message(
        diag::Severity::Error,
        i18n::format<i18n::Key::CliUnknownSubcommand>(
            language, unknown.name, parser.root_command().name()));
    if (!args.empty()) {
      diag::Origin origin = diag::argument_origin(1, unknown.name);
      origin.storage.argument.has_name = true;
      origin.storage.argument.name = unknown.name;
      builder.primary(origin);
    }
    if (!unknown.suggestion.empty()) {
      builder.help<i18n::Key::CliDidYouMeanSuggestion>(unknown.suggestion);
    }
    (void)builder.emit();
    return;
  }
  if (!outcome.is<ParseFailure>()) {
    return;
  }
  const ParseFailure& failure = outcome.get<ParseFailure>();
  for (usize i = 0; i < failure.errors.size(); ++i) {
    std::string suggestion = parse_flag_suggestion(i, failure.suggestions);
    append_parse_error(bag, failure.errors[i],
                       parse_error_message(failure.errors[i], language), args,
                       suggestion);
  }
  bag.emit_message(diag::Severity::Note,
                   i18n::format<i18n::Key::ArgTryHelp>(
                       language, parser.root_command().name()));
}

}  // namespace

term::ColorMode scan_color_mode(i32 argc, const char* const* argv) {
  if (argv == nullptr) {
    return term::ColorMode::Auto;
  }
  term::ColorMode mode = term::ColorMode::Auto;
  for (i32 i = 1; i < argc; ++i) {
    if (argv[i] == nullptr) {
      continue;
    }
    const std::string_view arg(argv[i]);
    std::string_view value;
    if (arg == "--color") {
      if (i + 1 >= argc || argv[i + 1] == nullptr) {
        continue;
      }
      value = std::string_view(argv[++i]);
    } else if (arg.starts_with("--color=")) {
      value = arg.substr(sizeof("--color=") - 1);
    } else {
      continue;
    }
    if (term::str_to_color_mode(value) != term::ColorMode::Unknown) {
      mode = term::str_to_color_mode(value);
    }
  }
  return mode;
}

i18n::Language scan_language(i32 argc, const char* const* argv) {
  i18n::Language language = i18n::Language::EnUs;
  if (argv == nullptr) {
    return language;
  }
  for (i32 i = 1; i < argc; ++i) {
    if (argv[i] == nullptr) {
      continue;
    }
    const std::string_view arg(argv[i]);
    std::string_view value;
    if (arg == "--lang") {
      if (i + 1 >= argc || argv[i + 1] == nullptr) {
        continue;
      }
      value = std::string_view(argv[++i]);
    } else if (arg.starts_with("--lang=")) {
      value = arg.substr(sizeof("--lang=") - 1);
    } else {
      continue;
    }
    if (const std::optional<i18n::Language> found =
            i18n::language_from_tag(value);
        found.has_value()) {
      language = *found;
    }
  }
  return language;
}

bool scan_json_mode(i32 argc, const char* const* argv) {
  if (argv == nullptr) {
    return false;
  }
  for (i32 i = 1; i < argc; ++i) {
    if (argv[i] != nullptr && std::string_view(argv[i]) == "--json") {
      return true;
    }
  }
  return false;
}

Interruption render_outcome(const arg::Parser& parser,
                            const ParseOutcome& outcome,
                            term::ColorMode color_mode,
                            i18n::Language language,
                            std::span<const std::string_view> args) {
  if (outcome.is<CliConfig>()) {
    return {};
  }
  const HelpFormatter help{language};
  if (outcome.is<HelpRequested>() || outcome.is<NoSubcommand>()) {
    return Interruption{
        .text = parser.help_message(
            help, term::console_color_style(term::Stream::Stdout, color_mode)),
        .errors = {},
    };
  }
  if (outcome.is<VersionRequested>()) {
    std::string text = parser.version_message(
        arg::DefaultVersionFormatter{},
        term::console_color_style(term::Stream::Stdout, color_mode));
    text += '\n';
    return Interruption{.text = std::move(text), .errors = {}};
  }
  const diag::RenderOptions error{
      .color = term::console_color_style(term::Stream::Stderr, color_mode) !=
               term::ColorStyle::Off,
      .language = language,
  };
  mem::Arena arena;
  arena.reserve(1u << 20);
  diag::DiagBag bag{arena, language};
  append_outcome_diagnostics(bag, parser, outcome, args);
  std::vector<std::string> errors;
  bag.for_each([&](const diag::Diagnostic& diagnostic) {
    errors.push_back(diag::render(diagnostic, error));
  });
  return Interruption{.text = {}, .errors = std::move(errors)};
}

std::string render_outcome_json(const arg::Parser& parser,
                                const ParseOutcome& outcome,
                                i18n::Language language,
                                std::span<const std::string_view> args) {
  mem::Arena arena;
  arena.reserve(1u << 20);
  diag::DiagBag bag{arena, language};
  append_outcome_diagnostics(bag, parser, outcome, args);
  Envelope envelope;
  envelope.command = std::nullopt;
  envelope.status = Status::Error;
  envelope.outcome = Outcome::Failed;
  envelope.path_base = io::current_working_directory();
  envelope.bag = &bag;
  return render_json(envelope, language);
}

std::optional<ResultCode> interruption_exit_code(const ParseOutcome& outcome) {
  if (outcome.is<CliConfig>()) {
    return std::nullopt;
  }
  if (outcome.is<HelpRequested>() || outcome.is<VersionRequested>() ||
      outcome.is<NoSubcommand>()) {
    return ResultCode::Success;
  }
  return ResultCode::ArgParseError;
}

}  // namespace cli
