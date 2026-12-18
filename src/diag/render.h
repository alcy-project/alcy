// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "diag/diagnostic.h"
#include "diag/origin.h"
#include "fmt/format.h"
#include "fpag/base/numeric.h"
#include "i18n/language.h"
#include "source/source.h"

namespace diag {
// Zero-copy source lookup for the renderer: both views borrow from storage
// owned by the caller (e.g. SourceManager's mapped files).
struct SourceText {
  std::string_view name;
  std::string_view bytes;
  // Whether the bytes came from a mapped file, which lets the output layer
  // spell the path relative to the invocation's working directory. A virtual
  // source keeps its logical name wherever the output goes.
  bool mapped = false;
};

// The 1-based line and display column a byte offset falls on, measured
// the way the renderer's caret is: UTF-8 code points, with a tab
// advancing to the next tab stop. An offset past the end clamps to the
// end of the buffer.
struct LineColumn {
  u32 line = 1;
  u32 column = 1;
};

LineColumn line_column(std::string_view bytes, u32 offset);

// The line and column of offsets in one text, each answer continuing the
// scan the previous one stopped at. A caller that asks in source order
// pays one pass over the text; one that asks out of order, or about
// another text, falls back to the scan line_column makes. The text stays
// the caller's and has to outlive the cursor.
class LineCursor {
 public:
  // Counts a line and a column the way line_column does, and clamps an
  // offset past the end the same way.
  LineColumn locate(std::string_view bytes, u32 offset);

 private:
  // The text the fields below describe.
  std::string_view scanned_;
  // The offset the scan reached, and the line and line start it found
  // there.
  u32 offset_ = 0;
  u32 line_ = 1;
  u32 line_start_ = 0;
  // The display column the scan reached: carried so a question on the
  // line the last one stopped in does not re-read the line's head.
  u32 col_ = 1;
};

// Returns the source text for a file id, or std::nullopt when the id does
// not name a known file - distinct from a known file whose bytes are
// empty. Must never allocate.
using SourceFetch = std::optional<SourceText> (*)(source::FileId file_id,
                                                  const void* ctx);

// The SourceFetch that answers from a source::SourceManager passed as
// the context: the name and bytes the file was registered under.
std::optional<SourceText> fetch_source(source::FileId file_id, const void* ctx);

// Resolved by the output layer, never by the renderer itself.
struct ConfigurationView {
  std::string_view target;
  std::string_view backend;
  std::string_view output_kind;
  std::string_view profile;
  std::string_view linker;
  std::string_view output;
};

// Presentation choices supplied by the output layer. The renderer does not
// inspect the terminal or environment.
struct RenderOptions {
  bool color = false;
  // Language the chrome is written in: the severity word, the note that
  // labels a secondary span, and the stand-in for a file the manager
  // cannot name. The message itself was composed in this language when it
  // was emitted, so a bag and these options disagree only if a caller
  // renders one bag under two languages.
  i18n::Language language = i18n::Language::EnUs;
  // Absolute invocation cwd used only for mapped paths. Empty preserves the
  // source's spelling. Virtual sources always keep their logical names.
  std::string_view path_base = "";
  ConfigurationView configuration = {};
};

// Spells a source path the way the output layer presents it: a mapped file
// relative to the invocation's working directory, anything else as-is.
std::string display_path(std::string_view name,
                         bool mapped,
                         const RenderOptions& options);

// The value a configuration origin reports, resolved against the options.
std::string_view configuration_value(ConfigurationField field,
                                     const RenderOptions& options);

// One line of a source text as the renderer reads it: the line the offset
// falls on, the column it sits at, where the line starts, and the line's
// characters.
struct SourceLine {
  // 1-based line number, and the display column line_column reports.
  u32 number = 1;
  u32 column = 1;
  // Byte offset the line starts at, so a caller converting a byte length
  // does not have to reverse the column arithmetic.
  u32 start = 0;
  std::string_view text;
};

// Where the lines of each text start, so the place of every diagnostic in a
// bag costs a search rather than a scan from the top of the file. A text is
// indexed from its second question on: the one diagnostic a file usually
// carries pays the scan it would have paid anyway and no memory. The texts
// stay the caller's and have to outlive the index.
class LineIndex {
 public:
  // Answers the way line_column does, and clamps an offset past the end the
  // same way.
  SourceLine line_at(source::FileId file_id,
                     std::string_view bytes,
                     u32 offset);

  // Answers by line number for a text the index has already seen: a
  // multi-line span renders its lines by number, and asking again for a
  // line the index holds costs one lookup. An unindexed text is indexed
  // first; a line past the end clamps to the last line.
  SourceLine line_at_number(source::FileId file_id,
                            std::string_view bytes,
                            u32 line_number);

 private:
  struct Text {
    source::FileId file_id = source::UNKNOWN_FILE;
    std::string_view bytes;
    // Byte offset of every line start, ascending, or empty until the text
    // is asked about a second time.
    std::vector<u32> starts;
    // The last place on a line that was asked about, and the column it sits
    // at. A bag walks one line left to right, so the next question there
    // continues from it instead of rescanning the line.
    u32 cursor_start = 0;
    u32 cursor_offset = 0;
    u32 cursor_column = 1;
    bool cursor_valid = false;
  };

  std::vector<Text> texts_;
};

// Renders one diagnostic into out. Snippets are single-line
// (multi-line spans are clipped to their first line); secondary labels
// render as location lines. Only out itself may grow; inputs are only read.
// Passing an index answers positions from it; without one every span is
// located by scanning the text.
void render(const Diagnostic& diag,
            fmt::memory_buffer& out,
            const RenderOptions& options = {},
            SourceFetch fetch = nullptr,
            const void* ctx = nullptr,
            LineIndex* lines = nullptr);

std::string render(const Diagnostic& diag, const RenderOptions& options = {});

// Adapts a SourceManager without giving the renderer ownership or ambient
// environment access.
std::optional<SourceText> fetch_source(source::FileId file_id, const void* ctx);

}  // namespace diag
