// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "diag/render.h"

#include <algorithm>
#include <charconv>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diag/diagnostic.h"
#include "diag/origin.h"
#include "diag/span.h"
#include "diag/stage.h"
#include "fmt/core.h"
#include "fmt/format.h"
#include "fpag/base/numeric.h"
#include "fpag/term/style.h"
#include "i18n/language.h"
#include "i18n/messages.h"
#include "path/path.h"
#include "source/source.h"
#include "text/markdown_inline.h"
#include "text/utf8.h"

namespace diag {

std::string display_path(std::string_view name,
                         bool mapped,
                         const RenderOptions& options) {
  if (!mapped || options.path_base.empty()) {
    return std::string(name);
  }
  auto path = path::Path::from_native(name);
  auto base = path::Path::from_native(options.path_base);
  if (path.is_err() || base.is_err()) {
    return std::string(name);
  }
  const path::Path normalized = std::move(path).unwrap();
  const path::Path root = std::move(base).unwrap();
  if (!normalized.is_absolute() || !root.is_absolute()) {
    return std::string(normalized.as_view());
  }
  const std::string_view path_text = normalized.as_view();
  const std::string_view root_text = root.as_view();
  if (path_text == root_text) {
    return ".";
  }
  const bool root_has_slash = root_text.size() == 1 && root_text[0] == '/';
  const std::string prefix =
      root_has_slash ? "/" : std::string(root_text) + "/";
  if (path_text.starts_with(prefix)) {
    return std::string(path_text.substr(prefix.size()));
  }
  return std::string(path_text);
}

std::string_view configuration_value(ConfigurationField field,
                                     const RenderOptions& options) {
  switch (field) {
    case ConfigurationField::Target: return options.configuration.target;
    case ConfigurationField::Backend: return options.configuration.backend;
    case ConfigurationField::OutputKind:
      return options.configuration.output_kind;
    case ConfigurationField::Profile: return options.configuration.profile;
    case ConfigurationField::Linker: return options.configuration.linker;
    case ConfigurationField::Output: return options.configuration.output;
  }
}

namespace {

constexpr u32 TAB_WIDTH = 4;
constexpr u32 MAX_CARET_RUN = 80;
constexpr usize SNIPPET_MAX_CELLS = 120;
constexpr u32 MAX_MULTILINE_LINES = 8;

std::string_view severity_text(Severity severity, i18n::Language language) {
  switch (severity) {
    case Severity::Error:
      return i18n::text<i18n::Key::RenderSeverityError>(language);
    case Severity::Warning:
      return i18n::text<i18n::Key::RenderSeverityWarning>(language);
    case Severity::Note:
      return i18n::text<i18n::Key::RenderSeverityNote>(language);
  }
}

constexpr char severity_code(Severity severity) {
  switch (severity) {
    case Severity::Error: return 'E';
    case Severity::Warning: return 'W';
    case Severity::Note: return 'N';
  }
}

constexpr std::string_view severity_color(Severity severity) {
  switch (severity) {
    case Severity::Error: return term::FG_RED;
    case Severity::Warning: return term::FG_YELLOW;
    case Severity::Note: return term::FG_CYAN;
  }
}

void append_text(fmt::memory_buffer& out, std::string_view text) {
  if (!text.empty()) {
    out.append(text.data(), text.data() + text.size());
  }
}

void append_number(fmt::memory_buffer& out, u64 value) {
  char buf[20];
  char* const end = std::to_chars(buf, buf + sizeof(buf), value).ptr;
  out.append(buf, end);
}

u32 decimal_width(u32 value) {
  u32 width = 1;
  while (value >= 10) {
    value /= 10;
    ++width;
  }
  return width;
}

void begin_style(fmt::memory_buffer& out,
                 bool enabled,
                 std::string_view color,
                 bool bold = false) {
  if (!enabled) {
    return;
  }
  if (bold) {
    append_text(out, term::BOLD);
  }
  append_text(out, color);
}

void end_style(fmt::memory_buffer& out, bool enabled) {
  if (enabled) {
    append_text(out, term::RESET);
  }
}

void append_colored(fmt::memory_buffer& out,
                    bool enabled,
                    std::string_view color,
                    std::string_view text) {
  begin_style(out, enabled, color);
  append_text(out, text);
  end_style(out, enabled);
}

void write_gutter(fmt::memory_buffer& out, u32 width) {
  for (u32 i = 0; i < width; ++i) {
    out.push_back(' ');
  }
  append_text(out, " |");
}

// Catalog messages may carry the inline markup layer the renderer
// understands (`code`, **strong**, *em*); the same grammar ssg uses,
// parsed once by text::parse_inline. Unmatched markers read as
// literal text. A link renders its label and drops the destination:
// a terminal has no reliable place to put a URL. With color disabled
// the markup is consumed without styling, so plain output carries no
// marker characters.
void append_markup_nodes(fmt::memory_buffer& out,
                         bool color,
                         const std::vector<text::InlineNode>& nodes) {
  for (const text::InlineNode& node : nodes) {
    switch (node.kind) {
      case text::InlineKind::Text: append_text(out, node.text); break;
      case text::InlineKind::Code:
        begin_style(out, color, term::FG_CYAN);
        append_text(out, node.text);
        end_style(out, color);
        break;
      case text::InlineKind::Strong:
        if (color) {
          append_text(out, term::BOLD);
        }
        append_markup_nodes(out, color, node.children);
        if (color) {
          append_text(out, term::RESET);
        }
        break;
      case text::InlineKind::Em:
        if (color) {
          append_text(out, term::ITALIC);
        }
        append_markup_nodes(out, color, node.children);
        if (color) {
          append_text(out, term::RESET);
        }
        break;
      case text::InlineKind::Link:
        append_markup_nodes(out, color, node.children);
        break;
    }
  }
}

void append_markup(fmt::memory_buffer& out,
                   bool color,
                   std::string_view message) {
  append_markup_nodes(out, color, text::parse_inline(message));
}

void append_marker(fmt::memory_buffer& out,
                   const Diagnostic& diag,
                   const RenderOptions& options) {
  begin_style(out, options.color, severity_color(diag.severity), true);
  append_text(out, severity_text(diag.severity, options.language));
  if (!diag.check_name.empty()) {
    out.push_back('[');
    append_text(out, diag.check_name);
    out.push_back(']');
  } else if (diag.code.has_value()) {
    out.push_back('[');
    out.push_back(severity_code(diag.severity));
    out.push_back(stage_letter(diag.code->stage));
    const u32 id = diag.code->id;
    if (id < 100) {
      out.push_back('0');
    }
    if (id < 10) {
      out.push_back('0');
    }
    append_number(out, id);
    out.push_back(']');
  }
  end_style(out, options.color);
  append_text(out, ": ");
  append_markup(out, options.color, diag.message);
  out.push_back('\n');
}

// Locates the 1-based line/column of a byte offset and extracts the line,
// counting the lines from the top of the text. Out-of-range offsets clamp to
// the end of the buffer.
SourceLine scan_line(std::string_view bytes, u32 offset) {
  if (offset > bytes.size()) {
    offset = static_cast<u32>(bytes.size());
  }
  u32 line = 1;
  u32 line_start = 0;
  for (u32 i = 0; i < offset; ++i) {
    if (bytes[i] == '\n') {
      ++line;
      line_start = i + 1;
    }
  }
  u32 line_end = static_cast<u32>(bytes.size());
  for (u32 i = line_start; i < static_cast<u32>(bytes.size()); ++i) {
    if (bytes[i] == '\n') {
      line_end = i;
      break;
    }
  }
  return {.number = line,
          .column = text::scalar_column(bytes, line_start, offset),
          .start = line_start,
          .text = bytes.substr(line_start, line_end - line_start)};
}

// Renders source text for the snippet, expanding tabs to the same width
// the column arithmetic assumes so the caret stays under its character.
// Tab stops count from the start of the line, matching display_column,
// not from wherever the output buffer happens to begin.
struct SnippetWindow {
  usize begin = 0;
  usize end = 0;
  bool clipped_left = false;
  bool clipped_right = false;
};

// The line's display width, with the walk capped at the snippet window:
// the clipping decision reads nothing past the cap, so a long line costs
// the cap per question instead of its full length. A line whose width
// fits the cap returns its exact width; a longer one returns whatever
// the walk reached when it passed the cap.
u32 snippet_cells_capped(std::string_view line) {
  u32 column = 1;
  usize at = 0;
  while (at < line.size()) {
    const text::Utf8Scalar scalar = text::decode_utf8(line, at);
    at += scalar.length;
    if (scalar.valid && scalar.value == '\t') {
      column = ((column - 1) / TAB_WIDTH + 1) * TAB_WIDTH + 1;
    } else {
      column += scalar.valid ? text::scalar_display_width(scalar.value) : 1;
    }
    if (column > SNIPPET_MAX_CELLS + 1) {
      break;
    }
  }
  return column;
}

usize line_end_boundary(std::string_view line, usize at) {
  while (at < line.size() && (static_cast<u8>(line[at]) & 0xC0) == 0x80) {
    ++at;
  }
  return at;
}

SnippetWindow snippet_window(std::string_view line, usize caret) {
  const u32 cells = snippet_cells_capped(line) - 1;
  if (cells <= SNIPPET_MAX_CELLS) {
    return {0, line.size(), false, false};
  }
  usize begin = caret > 40 ? caret - 40 : 0;
  begin = std::min(begin, line.size());
  begin = line_end_boundary(line, begin);
  usize end = begin;
  u32 used = 1;
  while (end < line.size()) {
    const text::Utf8Scalar scalar = text::decode_utf8(line, end);
    const u32 width =
        scalar.valid ? text::scalar_display_width(scalar.value) : 1;
    if (used + width > SNIPPET_MAX_CELLS + 1) {
      break;
    }
    used += width;
    end += scalar.length;
  }
  if (end == begin) {
    end = line_end_boundary(line, begin + 1);
  }
  return {begin, end, begin > 0, end < line.size()};
}

struct Entry {
  const Annotation* annotation = nullptr;
  Span span;
  bool primary = false;
};

struct FileGroup {
  source::FileId file = source::UNKNOWN_FILE;
  std::vector<Entry> entries;
};

// A marker run for one span, in display columns, after the snippet
// window's shift is applied and clipped to the window like the source
// text itself.
struct MarkerSeg {
  const Entry* entry = nullptr;
  u32 start = 0;
  u32 length = 0;
};

// Packs marker segments into rows so overlapping markers never share a
// line: segments are placed left to right, each on the first row where
// it starts at or after that row's last marker plus a cell of space.
std::vector<std::vector<const MarkerSeg*>> pack_marker_rows(
    const std::vector<MarkerSeg>& segments) {
  std::vector<const MarkerSeg*> sorted;
  sorted.reserve(segments.size());
  for (const MarkerSeg& seg : segments) {
    sorted.push_back(&seg);
  }
  std::stable_sort(sorted.begin(), sorted.end(),
                   [](const MarkerSeg* a, const MarkerSeg* b) {
                     if (a->start != b->start) {
                       return a->start < b->start;
                     }
                     return a->length > b->length;
                   });
  std::vector<std::vector<const MarkerSeg*>> rows;
  std::vector<u32> row_end;
  for (const MarkerSeg* seg : sorted) {
    bool placed = false;
    for (usize i = 0; i < rows.size(); ++i) {
      if (seg->start > row_end[i]) {
        rows[i].push_back(seg);
        row_end[i] = seg->start + seg->length;
        placed = true;
        break;
      }
    }
    if (!placed) {
      rows.push_back({seg});
      row_end.push_back(seg->start + seg->length);
    }
  }
  return rows;
}

class Renderer {
 public:
  Renderer(fmt::memory_buffer& out,
           const RenderOptions& options,
           SourceFetch fetch,
           const void* ctx,
           LineIndex& lines,
           const Diagnostic& diag)
      : out_(out),
        options_(options),
        fetch_(fetch),
        ctx_(ctx),
        lines_(lines),
        diag_(diag) {}

  void run(const Diagnostic& diag) {
    FileGroup primary_group;
    bool has_primary_group = false;
    std::vector<FileGroup> groups;
    std::vector<const Annotation*> other_origins;
    std::vector<const Annotation*> evaluations;

    if (diag.has_primary) {
      if (diag.primary.origin.kind == OriginKind::Text) {
        const TextOrigin& text = diag.primary.origin.storage.text;
        if (!text.has_range) {
          append_file_location(text.file, std::nullopt);
        } else {
          primary_group.file = text.file;
          primary_group.entries.push_back(Entry{
              &diag.primary, Span{text.file, text.offset, text.length}, true});
          has_primary_group = true;
        }
      } else {
        append_origin(diag.primary.origin, " --> ");
      }
    }

    for (u32 i = 0; i < diag.related_count; ++i) {
      const Annotation& annotation = diag.related[i];
      if (annotation.role == AnnotationRole::Evaluation) {
        evaluations.push_back(&annotation);
        continue;
      }
      if (annotation.origin.kind != OriginKind::Text) {
        other_origins.push_back(&annotation);
        continue;
      }
      const TextOrigin& text = annotation.origin.storage.text;
      if (!text.has_range) {
        append_text(out_, " = ");
        append_markup(out_, options_.color, annotation.message);
        append_file_location(text.file, std::nullopt);
        continue;
      }
      const Entry entry{&annotation, Span{text.file, text.offset, text.length},
                        false};
      if (has_primary_group && primary_group.file == text.file) {
        primary_group.entries.push_back(entry);
        continue;
      }
      FileGroup* found = nullptr;
      for (FileGroup& group : groups) {
        if (group.file == text.file) {
          found = &group;
          break;
        }
      }
      if (found == nullptr) {
        groups.push_back(FileGroup{});
        found = &groups.back();
        found->file = text.file;
      }
      found->entries.push_back(entry);
    }

    if (has_primary_group) {
      append_file_group(primary_group);
    }
    for (FileGroup& group : groups) {
      append_file_group(group);
    }
    for (const Annotation* annotation : other_origins) {
      append_text(out_, " = ");
      append_markup(out_, options_.color, annotation->message);
      append_origin(annotation->origin, " --> ");
    }
    for (const Annotation* annotation : evaluations) {
      append_text(out_, " = ");
      append_markup(out_, options_.color, annotation->message);
      if (annotation->origin.kind == OriginKind::Text &&
          annotation->origin.storage.text.has_range) {
        const TextOrigin& text = annotation->origin.storage.text;
        append_file_location(text.file, text.offset);
      } else if (annotation->origin.kind == OriginKind::Text) {
        append_file_location(annotation->origin.storage.text.file,
                             std::nullopt);
      } else {
        append_origin(annotation->origin, " --> ");
      }
    }
    append_notes(diag);
    append_suggestions(diag);
    if (diag.incomplete) {
      append_text(out_, " = note: ");
      append_markup(
          out_, options_.color,
          i18n::text<i18n::Key::RenderContextIncomplete>(options_.language));
      out_.push_back('\n');
    }
  }

 private:
  SourceText source(source::FileId file) {
    return fetch_ == nullptr ? SourceText{}
                             : fetch_(file, ctx_).value_or(SourceText{});
  }

  std::string display_path(std::string_view name, bool mapped) {
    return diag::display_path(name, mapped, options_);
  }

  std::string source_name(const SourceText& source) {
    if (source.name.empty()) {
      return std::string(
          i18n::text<i18n::Key::RenderUnknownFile>(options_.language));
    }
    return display_path(source.name, source.mapped);
  }

  void append_file_location(source::FileId file, std::optional<u32> offset) {
    const SourceText text = source(file);
    const std::string name = source_name(text);
    append_colored(out_, options_.color, term::FG_CYAN, name);
    if (!offset.has_value()) {
      out_.push_back('\n');
      return;
    }
    if (text.bytes.empty() || *offset > text.bytes.size()) {
      out_.push_back(':');
      append_number(out_, *offset);
      out_.push_back('\n');
      return;
    }
    const SourceLine info = lines_.line_at(file, text.bytes, *offset);
    out_.push_back(':');
    append_number(out_, info.number);
    out_.push_back(':');
    append_number(out_, info.column);
    out_.push_back('\n');
  }

  void append_expanded(std::string_view text) {
    u32 column = 1;
    for (usize at = 0; at < text.size();) {
      const text::Utf8Scalar scalar = text::decode_utf8(text, at);
      if (scalar.valid && scalar.value == '\t') {
        const u32 next = ((column - 1) / TAB_WIDTH + 1) * TAB_WIDTH + 1;
        for (u32 i = column; i < next; ++i) {
          out_.push_back(' ');
        }
        column = next;
      } else {
        append_text(out_, text.substr(at, scalar.length));
        column += scalar.valid ? text::scalar_display_width(scalar.value) : 1;
      }
      at += scalar.length;
    }
  }

  MarkerSeg marker_segment(const SourceText& text,
                           const SourceLine& info,
                           const SnippetWindow& window,
                           const Entry& entry) const {
    const usize base_offset = info.start + window.begin;
    const usize snippet_end = info.start + window.end;
    const usize begin = std::max<usize>(entry.span.offset, base_offset);
    const u64 requested_end =
        static_cast<u64>(entry.span.offset) + entry.span.length;
    const usize end = std::max(
        begin, static_cast<usize>(std::min<u64>(requested_end, snippet_end)));
    const u32 shift = window.clipped_left ? 3 : 0;
    const u32 start_col =
        text::display_column(text.bytes, base_offset, begin) + shift;
    const u32 end_col =
        text::display_column(text.bytes, base_offset, end) + shift;
    u32 carets = end_col > start_col ? end_col - start_col : 0;
    if (carets == 0) {
      carets = 1;
    }
    carets = std::min(carets, MAX_CARET_RUN);
    return MarkerSeg{&entry, start_col, carets};
  }

  void write_marker_run(const Entry& entry, u32 carets) {
    // The span the finding anchors on and the equal members of a grouped
    // finding are the places the diagnostic is about; every other label
    // is the context that explains them.
    const bool emphasized =
        entry.primary || entry.annotation->role == AnnotationRole::Peer;
    begin_style(out_, options_.color,
                emphasized ? severity_color(diag_.severity) : term::FG_CYAN);
    const char marker = emphasized ? '^' : '-';
    for (u32 i = 0; i < carets; ++i) {
      out_.push_back(marker);
    }
    end_style(out_, options_.color);
  }

  // A marker line for one row: every span in the row at its column.
  // One message rides along on the row itself -- the primary's, or the
  // leftmost labeled span when the row carries no primary -- and every
  // other labeled span prints a follow-up line beneath the row.
  void write_marker_row(u32 gutter, const std::vector<const MarkerSeg*>& row) {
    const MarkerSeg* inline_message = nullptr;
    for (const MarkerSeg* seg : row) {
      if (seg->entry->primary && !seg->entry->annotation->message.empty()) {
        inline_message = seg;
        break;
      }
    }
    if (inline_message == nullptr) {
      for (const MarkerSeg* seg : row) {
        if (!seg->entry->annotation->message.empty()) {
          inline_message = seg;
          break;
        }
      }
    }
    write_gutter(out_, gutter);
    out_.push_back(' ');
    u32 col = 1;
    for (const MarkerSeg* seg : row) {
      for (; col < seg->start; ++col) {
        out_.push_back(' ');
      }
      write_marker_run(*seg->entry, seg->length);
      col += seg->length;
    }
    if (inline_message != nullptr) {
      out_.push_back(' ');
      append_markup(out_, options_.color,
                    inline_message->entry->annotation->message);
    }
    out_.push_back('\n');
    for (const MarkerSeg* seg : row) {
      if (seg == inline_message || seg->entry->annotation->message.empty()) {
        continue;
      }
      write_marker_follow_up(gutter, *seg);
    }
  }

  // A follow-up line for a label whose message did not fit on its row:
  // the marker redrawn at its column, then the message.
  void write_marker_follow_up(u32 gutter, const MarkerSeg& seg) {
    const Entry& entry = *seg.entry;
    write_gutter(out_, gutter);
    out_.push_back(' ');
    for (u32 col = 1; col < seg.start; ++col) {
      out_.push_back(' ');
    }
    write_marker_run(entry, seg.length);
    out_.push_back(' ');
    append_markup(out_, options_.color, entry.annotation->message);
    out_.push_back('\n');
  }

  void append_single_line(const SourceText& text,
                          const SourceLine& info,
                          const std::vector<Entry>& entries,
                          u32 gutter,
                          bool leading_bare) {
    if (entries.size() > 1 &&
        snippet_cells_capped(info.text) - 1 > SNIPPET_MAX_CELLS) {
      for (const Entry& entry : entries) {
        append_single_line(text, info, {entry}, gutter, leading_bare);
      }
      return;
    }
    usize first_offset = entries.front().span.offset;
    for (const Entry& entry : entries) {
      first_offset = std::min<usize>(first_offset, entry.span.offset);
    }
    const usize caret =
        first_offset > info.start ? first_offset - info.start : 0;
    const SnippetWindow window = snippet_window(info.text, caret);
    if (leading_bare) {
      write_gutter(out_, gutter);
      out_.push_back('\n');
    }
    begin_style(out_, options_.color, term::FG_BLUE);
    append_number(out_, info.number);
    end_style(out_, options_.color);
    append_text(out_, " | ");
    if (window.clipped_left) {
      append_text(out_, "...");
    }
    append_expanded(info.text.substr(window.begin, window.end - window.begin));
    if (window.clipped_right) {
      append_text(out_, "...");
    }
    out_.push_back('\n');
    std::vector<MarkerSeg> segments;
    segments.reserve(entries.size());
    for (const Entry& entry : entries) {
      segments.push_back(marker_segment(text, info, window, entry));
    }
    const std::vector<std::vector<const MarkerSeg*>> rows =
        pack_marker_rows(segments);
    for (const std::vector<const MarkerSeg*>& row : rows) {
      write_marker_row(gutter, row);
    }
  }

  void append_omitted(u32 gutter, u32 count) {
    write_gutter(out_, gutter);
    append_text(out_, " ... ");
    if (count == 1) {
      i18n::format_to<i18n::Key::RenderLinesOmittedSingular>(
          std::back_inserter(out_), options_.language, count);
    } else {
      i18n::format_to<i18n::Key::RenderLinesOmittedPlural>(
          std::back_inserter(out_), options_.language, count);
    }
    out_.push_back('\n');
  }

  void append_multiline(const SourceText& text,
                        const Entry& entry,
                        u32 first_line,
                        u32 last_line,
                        u32 gutter,
                        bool leading_bare) {
    const u32 count = last_line - first_line + 1;
    std::vector<u32> numbers;
    if (count <= MAX_MULTILINE_LINES) {
      for (u32 line = first_line; line <= last_line; ++line) {
        numbers.push_back(line);
      }
    } else {
      for (u32 i = 0; i < MAX_MULTILINE_LINES / 2; ++i) {
        numbers.push_back(first_line + i);
        numbers.push_back(last_line - i);
      }
      std::sort(numbers.begin(), numbers.end());
      numbers.erase(std::unique(numbers.begin(), numbers.end()), numbers.end());
    }
    u32 previous = first_line;
    for (u32 i = 0; i < numbers.size(); ++i) {
      const u32 number = numbers[i];
      if (i != 0 && number > previous + 1) {
        append_omitted(gutter, number - previous - 1);
      }
      const SourceLine info =
          lines_.line_at_number(entry.span.file, text.bytes, number);
      Entry line_entry = entry;
      if (i + 1 != numbers.size()) {
        line_entry.annotation = &empty_annotation_;
      }
      append_single_line(text, info, {line_entry}, gutter, leading_bare);
      previous = number;
    }
  }

  void append_file_group(FileGroup& group) {
    std::stable_sort(group.entries.begin(), group.entries.end(),
                     [](const Entry& a, const Entry& b) {
                       if (a.span.offset != b.span.offset) {
                         return a.span.offset < b.span.offset;
                       }
                       return a.primary > b.primary;
                     });
    // The header points at the primary annotation even when a related
    // label sits earlier in the file.
    const Entry* primary_entry = nullptr;
    for (const Entry& entry : group.entries) {
      if (entry.primary) {
        primary_entry = &entry;
        break;
      }
    }
    const Entry& first =
        primary_entry != nullptr ? *primary_entry : group.entries.front();
    append_text(out_, " --> ");
    append_file_location(group.file, first.span.offset);
    const SourceText text = source(group.file);
    if (text.bytes.empty() || first.span.offset > text.bytes.size()) {
      return;
    }
    u32 max_line = 1;
    for (const Entry& entry : group.entries) {
      const SourceLine last = lines_.line_at(
          group.file, text.bytes,
          static_cast<u32>(std::min<u64>(
              static_cast<u64>(entry.span.offset) + entry.span.length,
              text.bytes.size())));
      max_line = std::max(max_line, last.number);
    }
    const u32 gutter = decimal_width(max_line);

    // One bare gutter opens the snippet and one closes it: the lines
    // between stand inside the box the notes below end.
    write_gutter(out_, gutter);
    out_.push_back('\n');

    usize at = 0;
    while (at < group.entries.size()) {
      const Entry& entry = group.entries[at];
      const SourceLine first_line =
          lines_.line_at(group.file, text.bytes, entry.span.offset);
      const u64 requested_end =
          static_cast<u64>(entry.span.offset) + entry.span.length;
      const u32 end_offset =
          static_cast<u32>(std::min<u64>(requested_end, text.bytes.size()));
      const SourceLine last_line =
          lines_.line_at(group.file, text.bytes, end_offset);
      if (first_line.number != last_line.number) {
        append_multiline(text, entry, first_line.number, last_line.number,
                         gutter, false);
        ++at;
        continue;
      }
      std::vector<Entry> same_line{entry};
      ++at;
      while (at < group.entries.size()) {
        const Entry& next = group.entries[at];
        const SourceLine next_first =
            lines_.line_at(group.file, text.bytes, next.span.offset);
        const u64 next_end_value =
            static_cast<u64>(next.span.offset) + next.span.length;
        const u32 next_end =
            static_cast<u32>(std::min<u64>(next_end_value, text.bytes.size()));
        const SourceLine next_last =
            lines_.line_at(group.file, text.bytes, next_end);
        if (next_first.number != first_line.number ||
            next_last.number != first_line.number) {
          break;
        }
        same_line.push_back(next);
        ++at;
      }
      append_single_line(text, first_line, same_line, gutter, false);
    }
    write_gutter(out_, gutter);
    out_.push_back('\n');
  }

  std::string_view configuration_field(ConfigurationField field) {
    switch (field) {
      case ConfigurationField::Target:
        return i18n::text<i18n::Key::RenderConfigurationTarget>(
            options_.language);
      case ConfigurationField::Backend:
        return i18n::text<i18n::Key::RenderConfigurationBackend>(
            options_.language);
      case ConfigurationField::OutputKind:
        return i18n::text<i18n::Key::RenderConfigurationOutputKind>(
            options_.language);
      case ConfigurationField::Profile:
        return i18n::text<i18n::Key::RenderConfigurationProfile>(
            options_.language);
      case ConfigurationField::Linker:
        return i18n::text<i18n::Key::RenderConfigurationLinker>(
            options_.language);
      case ConfigurationField::Output:
        return i18n::text<i18n::Key::RenderConfigurationOutput>(
            options_.language);
    }
  }

  std::string_view configuration_value(ConfigurationField field) {
    return diag::configuration_value(field, options_);
  }

  std::string_view selection_reason(SelectionReason reason) {
    switch (reason) {
      case SelectionReason::Default:
        return i18n::text<i18n::Key::RenderReasonDefault>(options_.language);
      case SelectionReason::Fallback:
        return i18n::text<i18n::Key::RenderReasonFallback>(options_.language);
      case SelectionReason::Inferred:
        return i18n::text<i18n::Key::RenderReasonInferred>(options_.language);
    }
  }

  void append_configuration(const ConfigurationOrigin& origin) {
    append_text(out_, " = ");
    append_text(out_,
                i18n::text<i18n::Key::RenderConfiguration>(options_.language));
    append_text(out_, ": ");
    append_text(out_, configuration_field(origin.field));
    out_.push_back('=');
    append_text(out_, configuration_value(origin.field));
    append_text(out_, " (");
    append_text(out_, selection_reason(origin.reason));
    append_text(out_, ")\n");
  }

  std::string_view io_error_name(IoErrorKind kind) {
    switch (kind) {
      case IoErrorKind::None: return "none";
      case IoErrorKind::NotFound: return "not_found";
      case IoErrorKind::OpenFailed: return "open_failed";
      case IoErrorKind::MapFailed: return "map_failed";
      case IoErrorKind::NotRegular: return "not_regular";
      case IoErrorKind::ReadFailed: return "read_failed";
      case IoErrorKind::WriteFailed: return "write_failed";
      case IoErrorKind::CreateDirectoryFailed: return "create_directory_failed";
      case IoErrorKind::SpawnFailed: return "spawn_failed";
      case IoErrorKind::WaitFailed: return "wait_failed";
      case IoErrorKind::PermissionDenied: return "permission_denied";
      case IoErrorKind::Other: return "other";
    }
  }

  void append_path(const PathOrigin& origin) {
    append_text(out_, "path: ");
    append_colored(out_, options_.color, term::FG_CYAN,
                   display_path(origin.path, true));
    out_.push_back('\n');
    if (origin.operation != PathOperation::None) {
      append_text(out_, " = ");
      append_text(out_,
                  i18n::text<i18n::Key::RenderOperation>(options_.language));
      append_text(out_, ": ");
      switch (origin.operation) {
        case PathOperation::None: break;
        case PathOperation::Read:
          append_text(out_, i18n::text<i18n::Key::RenderOperationRead>(
                                options_.language));
          break;
        case PathOperation::Write:
          append_text(out_, i18n::text<i18n::Key::RenderOperationWrite>(
                                options_.language));
          break;
        case PathOperation::CreateDirectory:
          append_text(out_,
                      i18n::text<i18n::Key::RenderOperationCreateDirectory>(
                          options_.language));
          break;
        case PathOperation::Execute:
          append_text(out_, i18n::text<i18n::Key::RenderOperationExecute>(
                                options_.language));
          break;
        case PathOperation::Map:
          append_text(out_, i18n::text<i18n::Key::RenderOperationMap>(
                                options_.language));
          break;
        case PathOperation::Stat:
          append_text(out_, i18n::text<i18n::Key::RenderOperationStat>(
                                options_.language));
          break;
      }
      out_.push_back('\n');
    }
    if (origin.error.kind != IoErrorKind::None) {
      append_text(out_, " = ");
      append_text(out_, i18n::text<i18n::Key::RenderCause>(options_.language));
      append_text(out_, ": ");
      if (!origin.error.system_message.empty()) {
        append_text(out_, origin.error.system_message);
      } else {
        append_text(out_, io_error_name(origin.error.kind));
      }
      out_.push_back('\n');
    }
  }

  void append_captured(std::string_view name, const CapturedOutput& output) {
    if (output.total_bytes == 0) {
      return;
    }
    append_text(out_, " = ");
    append_text(out_, name);
    append_text(out_, ":\n");
    append_text(out_, output.prefix);
    if (output.truncated) {
      if (!output.prefix.empty() && output.prefix.back() != '\n') {
        out_.push_back('\n');
      }
      const u64 retained = output.prefix.size() + output.suffix.size();
      const u64 omitted =
          output.total_bytes > retained ? output.total_bytes - retained : 0;
      append_text(out_, " = note: ");
      i18n::format_to<i18n::Key::RenderOutputTruncated>(
          std::back_inserter(out_), options_.language, omitted);
      out_.push_back('\n');
      append_text(out_, output.suffix);
    }
    if (!output.suffix.empty() && output.suffix.back() != '\n') {
      out_.push_back('\n');
    } else if (!output.truncated && !output.prefix.empty() &&
               output.prefix.back() != '\n') {
      out_.push_back('\n');
    }
  }

  void append_process(const ProcessOrigin& origin) {
    append_text(out_, "process: ");
    append_text(out_, origin.tool);
    append_text(out_, " (");
    switch (origin.status) {
      case ProcessStatus::Exit:
        i18n::format_to<i18n::Key::RenderProcessExit>(
            std::back_inserter(out_), options_.language, origin.status_code);
        break;
      case ProcessStatus::Signal:
        i18n::format_to<i18n::Key::RenderProcessSignal>(
            std::back_inserter(out_), options_.language, origin.status_code);
        break;
      case ProcessStatus::SpawnFailed:
        append_text(out_, i18n::text<i18n::Key::RenderProcessSpawnFailed>(
                              options_.language));
        break;
      case ProcessStatus::WaitFailed:
        append_text(out_, i18n::text<i18n::Key::RenderProcessWaitFailed>(
                              options_.language));
        break;
    }
    append_text(out_, ")\n");
    if (!origin.output_path.empty()) {
      append_text(out_, " = ");
      append_text(out_, i18n::text<i18n::Key::RenderOutput>(options_.language));
      append_text(out_, ": ");
      append_text(out_, display_path(origin.output_path, true));
      out_.push_back('\n');
    }
    append_captured(i18n::text<i18n::Key::RenderStdout>(options_.language),
                    origin.standard_output);
    append_captured(i18n::text<i18n::Key::RenderStderr>(options_.language),
                    origin.standard_error);
  }

  void append_origin(const Origin& origin, std::string_view prefix) {
    append_text(out_, prefix);
    switch (origin.kind) {
      case OriginKind::Text:
        append_file_location(
            origin.storage.text.file,
            origin.storage.text.has_range
                ? std::optional<u32>(origin.storage.text.offset)
                : std::nullopt);
        return;
      case OriginKind::Argument:
        append_text(out_, "argv[");
        append_number(out_, origin.storage.argument.argv_index);
        append_text(out_, "]: ");
        append_text(out_, origin.storage.argument.token);
        out_.push_back('\n');
        return;
      case OriginKind::Path: append_path(origin.storage.path); return;
      case OriginKind::Configuration:
        append_configuration(origin.storage.configuration);
        return;
      case OriginKind::Process: append_process(origin.storage.process); return;
    }
  }

  void append_note_line(std::string_view marker, std::string_view message) {
    append_text(out_, " = ");
    begin_style(out_, options_.color, term::FG_CYAN, true);
    append_text(out_, marker);
    end_style(out_, options_.color);
    append_text(out_, ": ");
    append_markup(out_, options_.color, message);
    out_.push_back('\n');
  }

  void append_notes(const Diagnostic& diag) {
    for (u32 i = 0; i < diag.note_count; ++i) {
      const Note& note = diag.notes[i];
      const std::string_view marker =
          note.kind == NoteKind::Help
              ? i18n::text<i18n::Key::RenderSeverityHelp>(options_.language)
              : i18n::text<i18n::Key::RenderSeverityNote>(options_.language);
      append_note_line(marker, note.message);
    }
  }

  void append_edit_location(const TextEdit& edit) {
    append_text(out_, " = ");
    append_text(out_, i18n::text<i18n::Key::RenderEdit>(options_.language));
    append_text(out_, ": ");
    append_file_location(edit.span.file, edit.span.offset);
  }

  // Whether the snippet the diagnostic draws already marks the bytes an
  // edit touches: the edit covers the whole primary or related span on
  // its file, so a location line would repeat a place the reader has
  // seen.
  bool edit_is_marked(const Diagnostic& diag, const TextEdit& edit) const {
    const auto covers = [&](source::FileId file, u32 offset, u32 length) {
      if (file != edit.span.file) {
        return false;
      }
      const u64 begin = offset;
      const u64 end = begin + length;
      return edit.span.offset <= begin &&
             end <= static_cast<u64>(edit.span.offset) + edit.span.length;
    };
    if (diag.has_primary && diag.primary.origin.kind == OriginKind::Text) {
      const TextOrigin& text = diag.primary.origin.storage.text;
      if (text.has_range && covers(text.file, text.offset, text.length)) {
        return true;
      }
    }
    for (u32 i = 0; i < diag.related_count; ++i) {
      const Annotation& annotation = diag.related[i];
      if (annotation.origin.kind != OriginKind::Text) {
        continue;
      }
      const TextOrigin& text = annotation.origin.storage.text;
      if (text.has_range && covers(text.file, text.offset, text.length)) {
        return true;
      }
    }
    return false;
  }

  // A preview of one line with every edit in one group applied.
  // nullopt when the line cannot be rewritten within the limits.
  std::optional<std::string> line_preview(const SourceLine& info,
                                          std::vector<const TextEdit*> edits) {
    std::sort(edits.begin(), edits.end(),
              [](const TextEdit* a, const TextEdit* b) {
                return a->span.offset > b->span.offset;
              });
    std::string preview(info.text);
    for (const TextEdit* edit : edits) {
      const u32 relative = edit->span.offset - info.start;
      if (relative > preview.size() ||
          edit->span.length > preview.size() - relative) {
        return std::nullopt;
      }
      preview.replace(relative, edit->span.length, edit->replacement);
    }
    if (preview.size() > 240 ||
        text::display_column(preview, 0, preview.size()) - 1 >
            SNIPPET_MAX_CELLS) {
      return std::nullopt;
    }
    return preview;
  }

  void append_suggestions(const Diagnostic& diag) {
    struct EditGroup {
      source::FileId file = source::UNKNOWN_FILE;
      u32 line = 0;
      u32 first_offset = 0;
      std::vector<const TextEdit*> edits;
    };
    for (u32 i = 0; i < diag.suggestion_count; ++i) {
      const Suggestion& suggestion = diag.suggestions[i];
      append_text(out_, " = help: ");
      append_markup(out_, options_.color, suggestion.message);
      out_.push_back('\n');

      // An edit preview reads as one line with the edits applied. Group
      // the edits per file and line so a multi-part suggestion prints as
      // the lines it rewrites rather than a list of byte offsets. An
      // edit that a preview cannot carry (multi-line span or replacement,
      // unknown or oversized source) sinks the whole suggestion to the
      // location list instead of half-rendering it.
      std::vector<EditGroup> groups;
      bool previewable = suggestion.edit_count > 0;
      for (u32 j = 0; j < suggestion.edit_count && previewable; ++j) {
        const TextEdit& edit = suggestion.edits[j];
        if (edit.replacement.find('\n') != std::string_view::npos) {
          previewable = false;
          break;
        }
        const SourceText text = source(edit.span.file);
        if (text.bytes.empty() || edit.span.offset > text.bytes.size()) {
          previewable = false;
          break;
        }
        const u64 end = static_cast<u64>(edit.span.offset) + edit.span.length;
        if (end > text.bytes.size()) {
          previewable = false;
          break;
        }
        const SourceLine start_line =
            lines_.line_at(edit.span.file, text.bytes, edit.span.offset);
        const SourceLine end_line = lines_.line_at(
            edit.span.file, text.bytes,
            static_cast<u32>(std::min<u64>(end, text.bytes.size())));
        const u64 line_end =
            static_cast<u64>(start_line.start) + start_line.text.size();
        if (start_line.number != end_line.number ||
            static_cast<u64>(edit.span.offset) + edit.span.length > line_end) {
          previewable = false;
          break;
        }
        EditGroup* group = nullptr;
        for (EditGroup& candidate : groups) {
          if (candidate.file == edit.span.file &&
              candidate.line == start_line.number) {
            group = &candidate;
            break;
          }
        }
        if (group == nullptr) {
          groups.push_back(EditGroup{.file = edit.span.file,
                                     .line = start_line.number,
                                     .first_offset = edit.span.offset,
                                     .edits = {}});
          group = &groups.back();
        } else {
          group->first_offset = std::min(group->first_offset, edit.span.offset);
        }
        group->edits.push_back(&edit);
      }
      if (previewable) {
        struct RenderedGroup {
          source::FileId file;
          u32 line;
          u32 first_offset;
          std::string preview;
        };
        std::vector<RenderedGroup> rendered;
        rendered.reserve(groups.size());
        for (EditGroup& group : groups) {
          const SourceText text = source(group.file);
          const SourceLine info =
              lines_.line_at(group.file, text.bytes, group.first_offset);
          std::optional<std::string> preview =
              line_preview(info, std::move(group.edits));
          if (!preview.has_value()) {
            previewable = false;
            break;
          }
          rendered.push_back(RenderedGroup{.file = group.file,
                                           .line = group.line,
                                           .first_offset = group.first_offset,
                                           .preview = std::move(*preview)});
        }
        if (previewable) {
          for (const RenderedGroup& group : rendered) {
            append_text(out_, " --> ");
            append_file_location(group.file, group.first_offset);
            begin_style(out_, options_.color, term::FG_BLUE);
            append_number(out_, group.line);
            end_style(out_, options_.color);
            append_text(out_, " | ");
            append_expanded(group.preview);
            out_.push_back('\n');
          }
        }
      }
      if (!previewable) {
        // Locations repeat the snippet when every edit sits inside a
        // span the reader has already seen, and an applicable repair of
        // that kind needs no byte list - the note below says how it is
        // applied. Anything else prints where it edits.
        bool marked =
            suggestion.applicability == Applicability::MachineApplicable;
        for (u32 j = 0; marked && j < suggestion.edit_count; ++j) {
          marked = edit_is_marked(diag, suggestion.edits[j]);
        }
        if (!marked) {
          for (u32 j = 0; j < suggestion.edit_count; ++j) {
            append_edit_location(suggestion.edits[j]);
          }
        }
      }
      // An applicable suggestion is one repair `alcy lint --fix`
      // applies, however many edits it groups; an advisory fix is not.
      if (suggestion.applicability == Applicability::MachineApplicable &&
          suggestion.edit_count >= 1) {
        append_note_line(
            i18n::text<i18n::Key::RenderSeverityNote>(options_.language),
            i18n::text<i18n::Key::RenderFixHint>(options_.language));
      }
    }
  }

  fmt::memory_buffer& out_;
  const RenderOptions& options_;
  SourceFetch fetch_;
  const void* ctx_;
  LineIndex& lines_;
  Diagnostic diag_;
  Annotation empty_annotation_{};
};

}  // namespace

LineColumn line_column(std::string_view bytes, u32 offset) {
  const SourceLine line = scan_line(bytes, offset);
  return {.line = line.number, .column = line.column};
}

LineColumn LineCursor::locate(std::string_view bytes, u32 offset) {
  if (offset > bytes.size()) {
    offset = static_cast<u32>(bytes.size());
  }
  if (bytes.data() != scanned_.data() || bytes.size() != scanned_.size() ||
      offset < offset_) {
    scanned_ = bytes;
    offset_ = 0;
    line_ = 1;
    line_start_ = 0;
    col_ = 1;
  }
  // One walk answers both questions: the line and the column advance
  // together, so a query on the line the last one stopped in reads only
  // the bytes between the two offsets, and display_column's walk from
  // the line's head disappears.
  u32 col = col_;
  for (u32 i = offset_; i < offset; ++i) {
    const u8 b = static_cast<u8>(bytes[i]);
    if (b == '\n') {
      ++line_;
      line_start_ = i + 1;
      col = 1;
    } else if ((b & 0xC0) == 0x80) {
      continue;
    } else {
      col = b == '\t' ? ((col - 1) / TAB_WIDTH + 1) * TAB_WIDTH + 1 : col + 1;
    }
  }
  offset_ = offset;
  col_ = col;
  return {.line = line_, .column = col};
}

SourceLine LineIndex::line_at(source::FileId file_id,
                              std::string_view bytes,
                              u32 offset) {
  if (offset > bytes.size()) {
    offset = static_cast<u32>(bytes.size());
  }
  Text* found = nullptr;
  for (Text& text : texts_) {
    if (text.file_id == file_id && text.bytes.data() == bytes.data() &&
        text.bytes.size() == bytes.size()) {
      found = &text;
      break;
    }
  }
  if (found == nullptr) {
    texts_.push_back(Text{.file_id = file_id, .bytes = bytes, .starts = {}});
    return scan_line(bytes, offset);
  }
  // The first question about a text was answered by the scan the renderer
  // would have made anyway, so the pass that fills the index is the second
  // one's to pay.
  if (found->starts.empty()) {
    found->starts.push_back(0);
    for (u32 i = 0; i < static_cast<u32>(bytes.size()); ++i) {
      if (bytes[i] == '\n') {
        found->starts.push_back(i + 1);
      }
    }
  }
  const std::vector<u32>& starts = found->starts;
  const auto after = std::upper_bound(starts.begin(), starts.end(), offset);
  const usize index = static_cast<usize>(after - starts.begin());
  const u32 start = starts[index - 1];
  u32 end = static_cast<u32>(bytes.size());
  if (after != starts.end()) {
    // The next line starts after a newline; the newline is not on this one.
    end = *after - 1;
  }
  // The header reports the scalar source column - the same position text
  // output, JSON, and the language's own column rule agree on - while the
  // caret below measures display cells from the snippet window. The cursor
  // carries the scalar walk the same way the display one does.
  u32 column = 0;
  if (found->cursor_valid && found->cursor_start == start &&
      offset >= found->cursor_offset) {
    column = text::scalar_column(bytes, found->cursor_offset, offset,
                                 found->cursor_column);
  } else {
    column = text::scalar_column(bytes, start, offset);
  }
  found->cursor_valid = true;
  found->cursor_start = start;
  found->cursor_offset = offset;
  found->cursor_column = column;
  return {.number = static_cast<u32>(index),
          .column = column,
          .start = start,
          .text = bytes.substr(start, end - start)};
}

SourceLine LineIndex::line_at_number(source::FileId file_id,
                                     std::string_view bytes,
                                     u32 line_number) {
  if (line_number == 0 || line_number == 1) {
    return scan_line(bytes, 0);
  }
  Text* found = nullptr;
  for (Text& text : texts_) {
    if (text.file_id == file_id && text.bytes.data() == bytes.data() &&
        text.bytes.size() == bytes.size()) {
      found = &text;
      break;
    }
  }
  if (found == nullptr) {
    texts_.push_back(Text{.file_id = file_id, .bytes = bytes, .starts = {}});
    found = &texts_.back();
  }
  if (found->starts.empty()) {
    found->starts.push_back(0);
    for (u32 i = 0; i < static_cast<u32>(bytes.size()); ++i) {
      if (bytes[i] == '\n') {
        found->starts.push_back(i + 1);
      }
    }
  }
  if (line_number >= found->starts.size()) {
    return scan_line(bytes, static_cast<u32>(bytes.size()));
  }
  const u32 start = found->starts[line_number - 1];
  u32 end = static_cast<u32>(bytes.size());
  if (line_number < found->starts.size()) {
    end = found->starts[line_number] - 1;
  }
  return {.number = line_number,
          .column = 1,
          .start = start,
          .text = bytes.substr(start, end - start)};
}

std::string render(const Diagnostic& diag, const RenderOptions& options) {
  fmt::memory_buffer out;
  render(diag, out, options);
  return std::string(out.data(), out.size());
}

void render(const Diagnostic& diag,
            fmt::memory_buffer& out,
            const RenderOptions& options,
            SourceFetch fetch,
            const void* ctx,
            LineIndex* lines) {
  append_marker(out, diag, options);
  LineIndex local;
  Renderer renderer(out, options, fetch, ctx, lines == nullptr ? local : *lines,
                    diag);
  renderer.run(diag);
}

std::optional<SourceText> fetch_source(source::FileId file_id,
                                       const void* ctx) {
  const auto* sources = static_cast<const source::SourceManager*>(ctx);
  const std::optional<std::string_view> name = sources->name(file_id);
  const std::optional<std::string_view> bytes = sources->bytes(file_id);
  if (!name.has_value() || !bytes.has_value()) {
    return std::nullopt;
  }
  return SourceText{*name, *bytes, sources->is_mapped(file_id)};
}

}  // namespace diag
