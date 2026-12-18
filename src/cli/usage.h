// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cli/suggest.h"
#include "fpag/arg/command.h"
#include "fpag/arg/help_formatter.h"
#include "fpag/arg/parse_error.h"
#include "fpag/base/numeric.h"
#include "fpag/term/color_style.h"
#include "i18n/language.h"
#include "i18n/messages.h"

namespace cli {

// Every string a parser points at, one table per language.
//
// fpag's Arg holds its help text as a view, so the text has to outlive
// every parser built from it. A table is filled on first use and lives
// as long as the process, which is what lets a test build a second
// parser over text the first one already used. It holds every message
// in the catalog, so any key a parser or a report asks for has a view.
class UsageText {
 public:
  explicit UsageText(i18n::Language language);

  // The text of one message, rendered for this language. Every key in
  // the catalog is filled, so this is never empty.
  std::string_view text(i18n::Key key) const {
    return texts_[static_cast<usize>(key)];
  }

  // Renders one message into this table. Only the messages the cli
  // renders belong here.
  void set(i18n::Key key, std::string value) {
    texts_[static_cast<usize>(key)] = std::move(value);
  }

 private:
  std::vector<std::string> texts_;
};

// The table for one language, built on first use.
const UsageText& usage_text(i18n::Language language);

// The help as the invocation's language writes it, in the layout fpag
// lays out: the option column, the description column, and the labels
// between them. The labels and the descriptions come from the catalog;
// the columns, the brackets, and the flag spellings are structure, and
// no language reorders them.
struct HelpFormatter {
  i18n::Language language = i18n::Language::EnUs;

  std::string operator()(const arg::HelpContext& context,
                         term::ColorStyle color_style) const;
};

std::string parse_error_message(const arg::ParseError& error,
                                i18n::Language language);

// The errors a rejected command line produced, as the blocks
// `diag::render` makes of them: one per error, then the note that points
// at `--help`.
//
// Each error is a message, so the catalog composes it against the flag
// and the value the parser rejected, and the marker in front of it and
// the punctuation after it belong to the renderer. A suggestion joins
// the message it explains rather than taking a line of its own, because
// a block is a run of lines and only the first one carries the marker.
//
// Rendering happens here rather than at the call site because a
// diagnostic views the text the catalog formats on demand, and the view
// has to become a block before that text goes away.
std::vector<std::string> render_parse_errors(
    std::string_view command_name,
    const std::vector<arg::ParseError>& errors,
    std::span<const FlagSuggestion> suggestions,
    term::ColorStyle color_style,
    i18n::Language language = i18n::Language::EnUs);

}  // namespace cli
