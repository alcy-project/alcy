// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "cli/usage.h"

#include <algorithm>
#include <array>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cli/suggest.h"
#include "debug/fatal.h"
#include "diag/diagnostic.h"
#include "diag/markup.h"
#include "diag/render.h"
#include "fmt/base.h"
#include "fmt/core.h"
#include "fmt/format.h"
#include "fpag/arg/arg.h"
#include "fpag/arg/command.h"
#include "fpag/arg/error_code.h"
#include "fpag/arg/parse_error.h"
#include "fpag/base/numeric.h"
#include "fpag/term/color_style.h"
#include "fpag/term/style.h"
#include "i18n/language.h"
#include "i18n/messages.h"

namespace cli {

namespace {

using i18n::Key;
using i18n::Language;

// The option column of one flag: "  -o, --output <value>". The accepted
// choices are shown joined unless the argument carries a value name, which
// the author sets to keep an unwieldy list (a long target list) out of
// the help; a plain name with no choices shows a placeholder.
std::string format_option_spec(const arg::Arg& argument, Language language) {
  std::string spec;
  spec.reserve(64);

  spec += "  ";
  if (argument.short_name()) {
    spec += '-';
    spec += *argument.short_name();
    if (!argument.long_name().empty()) {
      spec += ", ";
    }
  } else {
    spec += "    ";
  }

  if (!argument.long_name().empty()) {
    spec += "--";
    spec += argument.long_name();
  }

  const bool plain_flag = argument.is_flag() && !argument.is_optional_value();
  if (!plain_flag) {
    std::string choices;
    if (!argument.value_name().empty()) {
      choices = std::string(argument.value_name());
    } else if (!argument.choices().empty()) {
      for (usize i = 0; i < argument.choices().size(); ++i) {
        if (i > 0) {
          choices += '|';
        }
        choices += argument.choices()[i];
      }
    } else {
      choices = i18n::text<Key::ArgValueName>(language);
    }
    if (argument.is_optional_value()) {
      spec += "[=";
      spec += choices;
      spec += ']';
    } else {
      spec += " <";
      spec += choices;
      spec += '>';
    }
  }

  return spec;
}

// The description text broken into lines that fit `available` columns:
// whole words where they fit, a hard break for a word that does not.
// The styled text broken into lines that fit `available` visible
// columns: whole words where they fit, a hard break for a word that
// does not. ANSI style sequences ride along and count as nothing, so
// a span opened before the break keeps its style across the seam; the
// catalog's spans are a word or two, which keeps the seam rare.
std::vector<std::string> wrap_styled(std::string_view text, usize available) {
  std::vector<std::string> lines;
  if (available == 0) {
    lines.emplace_back(text);
    return lines;
  }
  usize line_start = 0;
  usize line_visible = 0;
  std::optional<usize> last_space;
  usize at = 0;
  const auto flush_to = [&](usize end) {
    lines.emplace_back(text.substr(line_start, end - line_start));
  };
  while (at < text.size()) {
    if (text[at] == '\x1b') {
      // A style sequence: past the introducer to its final byte in
      // @..~, occupying no column.
      at += 2;
      while (at < text.size() && (text[at] < '@' || text[at] > '~')) {
        ++at;
      }
      if (at < text.size()) {
        ++at;
      }
      continue;
    }
    if (text[at] == ' ') {
      last_space = at;
    }
    ++line_visible;
    ++at;
    if (line_visible < available || at == text.size()) {
      continue;
    }
    if (last_space.has_value() && *last_space > line_start) {
      flush_to(*last_space);
      at = *last_space + 1;
    } else {
      flush_to(at);
    }
    line_start = at;
    line_visible = 0;
    last_space.reset();
  }
  if (line_start < text.size() || lines.empty()) {
    flush_to(text.size());
  }
  return lines;
}

void render_option_line(std::back_insert_iterator<std::string> out,
                        std::string_view option_spec,
                        usize column,
                        usize total_width,
                        std::string_view help_text,
                        std::string_view default_value,
                        bool default_when_given,
                        bool is_required,
                        term::ColorStyle color_style,
                        Language language) {
  const char* italic = term::style_code(term::ITALIC, color_style);
  const char* reset = term::style_code(term::RESET, color_style);
  const char* bright_cyan = term::style_code(term::FG_BRIGHT_CYAN, color_style);
  const char* gray = term::style_code(term::FG_GRAY, color_style);

  std::string description{help_text};
  // A flag that takes an optional value spends its default on the bare
  // flag, not on the flag's absence, so "(default: x)" would read as a
  // promise the flag never makes. Its description states the bare form.
  if (!default_value.empty() && !default_when_given) {
    description += ' ';
    description += i18n::format<Key::ArgDefault>(language, default_value);
  }
  const std::string_view required_text = i18n::text<Key::ArgRequired>(language);
  if (is_required) {
    description += ' ';
    description += required_text;
  }

  // Descriptions start two columns past the widest spec that stays in
  // the column. A spec past the column cap puts its description on the
  // next line, aligned with the rest, rather than pushing every other
  // line's description to the right.
  const usize description_column = column + 2;
  const usize available =
      total_width > description_column ? total_width - description_column : 0;
  usize description_width = 0;
  const std::string styled = diag::consume_markup(
      description, color_style != term::ColorStyle::Off, description_width);
  const std::vector<std::string> lines = wrap_styled(styled, available);

  fmt::format_to(out, "{}{}{}", bright_cyan, option_spec, reset);
  if (option_spec.size() > column) {
    fmt::format_to(out, "\n{:>{}}", "", description_column);
  } else {
    fmt::format_to(out, "{:>{}}  ", "", column - option_spec.size());
  }
  for (usize i = 0; i < lines.size(); ++i) {
    if (i > 0) {
      fmt::format_to(out, "\n{:>{}}", "", description_column);
    }
    std::string_view line = lines[i];
    if (is_required && i + 1 == lines.size()) {
      // The marker rides at the end of the last line, styled.
      const usize at = line.rfind(required_text);
      if (at != std::string_view::npos) {
        fmt::format_to(out, "{}{}{}{}{}", line.substr(0, at), gray, italic,
                       line.substr(at), reset);
        continue;
      }
    }
    fmt::format_to(out, "{}", line);
  }
  fmt::format_to(out, "\n");
}

}  // namespace

// One set() call per message key, so the constructor grows a statement
// with every message the catalog gains.
// NOLINTNEXTLINE(google-readability-function-size)
UsageText::UsageText(Language language)
    : texts_(static_cast<usize>(i18n::KEY_COUNT)) {
  // Fill from the catalog's own key list. A key added to messages.def
  // gets its text here without a second edit, so an argument can no
  // longer reach the parser with an empty help string.
#define ALCY_SET_USAGE_TEXT(Name, Severity, Stage, Text) \
  set(Key::Name, std::string(i18n::raw_text<Key::Name>(language)));
  ALCY_I18N_FOREACH_KEY_EN_US(ALCY_SET_USAGE_TEXT)
#undef ALCY_SET_USAGE_TEXT
}

const UsageText& usage_text(Language language) {
  static const std::array<UsageText, i18n::LANGUAGE_COUNT> tables = {
      UsageText{Language::EnUs},
  };
  return tables[static_cast<usize>(language)];
}

std::string HelpFormatter::operator()(const arg::HelpContext& context,
                                      term::ColorStyle color_style) const {
  const arg::Command& command = context.command;
  std::string result;

  constexpr usize MARGIN = 512;
  constexpr usize ESTIMATED_STR_LEN_PER_ARGS = 128;
  result.reserve(MARGIN + command.args().size() * ESTIMATED_STR_LEN_PER_ARGS);

  auto out = std::back_inserter(result);

  // Help lines wrap at this width, whatever the terminal is: the
  // output stays the same read through a pipe as on a screen, and
  // fits the narrowest terminal anyone runs it in.
  constexpr usize HELP_WIDTH = 80;
  // The widest spec a description may share a line with. Longer specs
  // put their description on the next line instead.
  constexpr usize MAX_OPTION_COLUMN = 25;

  const bool color = color_style != term::ColorStyle::Off;
  const char* bold = term::style_code(term::BOLD, color_style);
  const char* underline = term::style_code(term::UNDERLINE, color_style);
  const char* reset = term::style_code(term::RESET, color_style);
  const char* blue = term::style_code(term::FG_BLUE, color_style);
  const char* bright_magenta =
      term::style_code(term::FG_BRIGHT_MAGENTA, color_style);

  // The fully spelled command: the ancestors the help was reached
  // through, outermost first, then the command itself, so a nested
  // subcommand reads "alcy a b c" however deep the tree grows.
  std::string command_path;
  for (const arg::Command* const ancestor : context.ancestors) {
    if (!ancestor->name().empty()) {
      if (!command_path.empty()) {
        command_path += ' ';
      }
      command_path += ancestor->name();
    }
  }
  if (!command.name().empty()) {
    if (!command_path.empty()) {
      command_path += ' ';
    }
    command_path += command.name();
  }

  // Only the root help wears a title, centered. A subcommand is
  // identified by its Usage line further down; repeating the path
  // as a heading above its about text adds nothing.
  const bool centered = context.ancestors.empty();
  if (centered && !command_path.empty()) {
    const usize pad = centered && command_path.size() < HELP_WIDTH
                          ? (HELP_WIDTH - command_path.size()) / 2
                          : 0;
    fmt::format_to(out, "{:>{}}{}{}{}{}\n\n", "", pad, bold, underline,
                   command_path, reset);
  }

  if (!command.about().empty()) {
    usize about_width = 0;
    const std::string about =
        diag::consume_markup(command.about(), color, about_width);
    const std::vector<std::string> about_lines = wrap_styled(about, HELP_WIDTH);
    for (const std::string& line : about_lines) {
      const usize line_width = diag::visible_width(line);
      const usize pad = centered && line_width < HELP_WIDTH
                            ? (HELP_WIDTH - line_width) / 2
                            : 0;
      fmt::format_to(out, "{:>{}}{}{}{}\n", "", pad, blue, line, reset);
    }
    fmt::format_to(out, "\n");
  }

  constexpr usize MIN_DESCRIPTION_MARGIN = 20;
  if (!command.subcommands().empty()) {
    fmt::format_to(out, "{}{}{}{}: {}{}{} {}{}[{}]{} {}{}[{}]{}\n", bold,
                   underline, i18n::text<Key::ArgUsage>(language), reset, bold,
                   command_path, reset, bright_magenta, bold,
                   i18n::text<Key::ArgOptions>(language), reset, bright_magenta,
                   bold, i18n::text<Key::ArgCommand>(language), reset);
    fmt::format_to(out, "\n{}{}{}{}:\n", bold, underline,
                   i18n::text<Key::ArgCommands>(language), reset);

    // Command names are short; their column is the widest name, with
    // no floor pushing every description right.
    usize widest_command = 0;
    for (const arg::Command& sub : command.subcommands()) {
      widest_command = std::max(widest_command, sub.name().length());
    }
    const usize command_column = widest_command + 4;
    for (const arg::Command& sub : command.subcommands()) {
      usize sub_width = 0;
      const std::string sub_about =
          diag::consume_markup(sub.about(), color, sub_width);
      const std::vector<std::string> lines = wrap_styled(
          sub_about,
          HELP_WIDTH > command_column ? HELP_WIDTH - command_column : 0);
      fmt::format_to(out, "  {:<{}}  ", sub.name(), widest_command);
      for (usize i = 0; i < lines.size(); ++i) {
        if (i > 0) {
          fmt::format_to(out, "\n{:>{}}", "", command_column);
        }
        fmt::format_to(out, "{}", lines[i]);
      }
      fmt::format_to(out, "\n");
    }
  } else {
    fmt::format_to(out, "{}{}{}{}: {}{}{} {}{}[{}]{}\n", bold, underline,
                   i18n::text<Key::ArgUsage>(language), reset, bold,
                   command_path, reset, bright_magenta, bold,
                   i18n::text<Key::ArgOptions>(language), reset);
  }

  fmt::format_to(out, "\n{}{}{}{}:\n", bold, underline,
                 i18n::text<Key::ArgOptions>(language), reset);

  // The flags of the commands a subcommand was reached through are as
  // much a part of its command line as its own. Show them in a section
  // of their own, so a reader can tell where each flag comes from.
  std::vector<std::string_view> seen;
  std::vector<const arg::Arg*> inherited;
  for (const arg::Command* const ancestor : context.ancestors) {
    for (const arg::Arg& argument : ancestor->args()) {
      if (std::find(seen.begin(), seen.end(), argument.name()) == seen.end()) {
        seen.push_back(argument.name());
        inherited.push_back(&argument);
      }
    }
  }

  // One column width for both sections: a flag's description lines up
  // whichever of the two it appears in. The column is the widest spec
  // that fits the cap; a spec past it does not widen the column for
  // every other line.
  usize option_column = MIN_DESCRIPTION_MARGIN;
  std::vector<std::string> specs;
  specs.reserve(command.args().size());
  for (const arg::Arg& argument : command.args()) {
    specs.push_back(format_option_spec(argument, language));
    if (specs.back().size() <= MAX_OPTION_COLUMN) {
      option_column = std::max(option_column, specs.back().size());
    }
  }
  std::vector<std::string> inherited_specs;
  inherited_specs.reserve(inherited.size());
  for (const arg::Arg* const argument : inherited) {
    inherited_specs.push_back(format_option_spec(*argument, language));
    if (inherited_specs.back().size() <= MAX_OPTION_COLUMN) {
      option_column = std::max(option_column, inherited_specs.back().size());
    }
  }

  for (usize i = 0; i < command.args().size(); ++i) {
    const arg::Arg& argument = command.args()[i];
    render_option_line(out, specs[i], option_column, HELP_WIDTH,
                       argument.help(), argument.default_value(),
                       argument.is_optional_value(), argument.is_required(),
                       color_style, language);
  }

  if (!inherited.empty()) {
    fmt::format_to(out, "\n{}{}{}{}:\n", bold, underline,
                   i18n::text<Key::ArgGlobalOptions>(language), reset);
    for (usize i = 0; i < inherited.size(); ++i) {
      const arg::Arg& argument = *inherited[i];
      render_option_line(out, inherited_specs[i], option_column, HELP_WIDTH,
                         argument.help(), argument.default_value(),
                         argument.is_optional_value(), argument.is_required(),
                         color_style, language);
    }
  }

  if (command.builtin_enabled()) {
    render_option_line(out, "  -h, --help", option_column, HELP_WIDTH,
                       i18n::text<Key::ArgHelpOption>(language), "", false,
                       false, color_style, language);
    if (!command.version().empty()) {
      render_option_line(out, "  -v, --version", option_column, HELP_WIDTH,
                         i18n::text<Key::ArgVersionOption>(language), "", false,
                         false, color_style, language);
    }
  }

  return result;
}

// The message for one parse error, with the flag and the value the
// parser rejected. Each code is one message, so the catalog decides which
// arguments it takes and the build checks that the two agree.
std::string parse_error_message(const arg::ParseError& error,
                                i18n::Language language) {
  using i18n::Key;
  switch (error.code) {
    case arg::ErrorCode::InvalidArgCount:
      return i18n::format<Key::ArgInvalidArgCount>(language, error.context,
                                                   error.value);
    case arg::ErrorCode::NullMatchesPointer:
      return i18n::format<Key::ArgNullMatchesPointer>(language);
    case arg::ErrorCode::UnknownLongOption:
      return i18n::format<Key::ArgUnknownLongOption>(language, error.context);
    case arg::ErrorCode::UnknownShortOption:
      return i18n::format<Key::ArgUnknownShortOption>(language, error.context);
    case arg::ErrorCode::MissingValueForOption:
      return i18n::format<Key::ArgMissingValueForOption>(language,
                                                         error.context);
    case arg::ErrorCode::FlagTakesNoValue:
      return i18n::format<Key::ArgFlagTakesNoValue>(language, error.context);
    case arg::ErrorCode::MissingRequiredArgument:
      return i18n::format<Key::ArgMissingRequiredArgument>(language,
                                                           error.context);
    case arg::ErrorCode::DuplicateOption:
      return i18n::format<Key::ArgDuplicateOption>(language, error.context);
    case arg::ErrorCode::InvalidChoice:
      return i18n::format<Key::ArgInvalidChoice>(language, error.context,
                                                 error.value);
    case arg::ErrorCode::InvalidValue:
      return i18n::format<Key::ArgInvalidValue>(language, error.context,
                                                error.value);
    case arg::ErrorCode::None:
      // The parser reported no reason, so there is none to report. The
      // block is still an error, so a reader is not left wondering
      // whether the run succeeded.
      return i18n::format<Key::CliInvalidConfiguration>(language);
  }
  UNREACHABLE();
}

// The flag spelling a suggestion names, or nothing. A suggestion belongs
// to the error it explains, so it joins that error's message. An index
// past the errors matches nothing, which keeps a stale suggestion from
// rendering against the wrong error.
std::string parse_error_suggestion(
    usize index,
    std::span<const FlagSuggestion> suggestions) {
  for (const FlagSuggestion& suggestion : suggestions) {
    if (suggestion.error_index == index) {
      return fmt::format("--{}", suggestion.flag);
    }
  }
  return "";
}

std::vector<std::string> render_parse_errors(
    std::string_view command_name,
    const std::vector<arg::ParseError>& errors,
    std::span<const FlagSuggestion> suggestions,
    term::ColorStyle color_style,
    i18n::Language language) {
  const diag::RenderOptions options{
      .color = color_style != term::ColorStyle::Off,
      .language = language,
  };
  std::vector<std::string> blocks;
  blocks.reserve(errors.size() + 1);
  for (usize i = 0; i < errors.size(); ++i) {
    std::string message = parse_error_message(errors[i], language);
    std::string suggestion = parse_error_suggestion(i, suggestions);
    if (!suggestion.empty()) {
      message = i18n::format<i18n::Key::CliDidYouMean>(
          language, std::move(message), std::move(suggestion));
    }
    blocks.push_back(
        diag::render(diag::message(diag::Severity::Error, message), options));
  }
  // Where to read more is advice rather than an error, so it is a note:
  // the same marker, with a word that says which it is.
  blocks.push_back(diag::render(
      diag::message(diag::Severity::Note, i18n::format<i18n::Key::ArgTryHelp>(
                                              language, command_name)),
      options));
  return blocks;
}

}  // namespace cli
