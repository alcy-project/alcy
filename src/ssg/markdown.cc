// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "ssg/markdown.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "text/markdown_inline.h"

namespace ssg {
namespace {

std::string_view trim(std::string_view text) {
  usize start = 0;
  usize end = text.size();
  while (start < end && (text[start] == ' ' || text[start] == '\t')) {
    start++;
  }
  while (end > start && (text[end - 1] == ' ' || text[end - 1] == '\t')) {
    end--;
  }
  return text.substr(start, end - start);
}

bool starts_with(std::string_view text, std::string_view prefix) {
  return text.size() >= prefix.size() &&
         text.substr(0, prefix.size()) == prefix;
}

// ATX heading: one to six `#`, at least one space, the text is the rest.
bool match_heading(std::string_view line, i32* level, std::string* text) {
  usize count = 0;
  while (count < line.size() && line[count] == '#') {
    count++;
  }
  if (count == 0 || count > 6 || count >= line.size()) {
    return false;
  }
  if (line[count] != ' ' && line[count] != '\t') {
    return false;
  }
  *level = static_cast<i32>(count);
  *text = std::string(trim(line.substr(count + 1)));
  return true;
}

bool match_unordered(std::string_view line, std::string* item) {
  if (line.size() < 2) {
    return false;
  }
  if ((line[0] == '-' || line[0] == '*') && line[1] == ' ') {
    *item = std::string(trim(line.substr(2)));
    return true;
  }
  return false;
}

bool match_ordered(std::string_view line, std::string* item) {
  usize count = 0;
  while (count < line.size() && line[count] >= '0' && line[count] <= '9') {
    count++;
  }
  if (count == 0 || count + 2 > line.size()) {
    return false;
  }
  if (line[count] != '.' || line[count + 1] != ' ') {
    return false;
  }
  *item = std::string(trim(line.substr(count + 2)));
  return true;
}

bool match_quote(std::string_view line, std::string* text) {
  if (line.empty() || line.front() != '>') {
    return false;
  }
  std::string_view rest = line.substr(1);
  if (!rest.empty() && rest.front() == ' ') {
    rest = rest.substr(1);
  }
  *text = std::string(trim(rest));
  return true;
}

bool match_fence(std::string_view line, std::string* info) {
  if (!starts_with(line, "```")) {
    return false;
  }
  *info = std::string(trim(line.substr(3)));
  return true;
}

bool is_table_line(std::string_view line) {
  const std::string_view view = trim(line);
  return !view.empty() && view.front() == '|';
}

bool is_block_start(std::string_view line) {
  if (trim(line).empty()) {
    return true;
  }
  std::string unused;
  i32 level = 0;
  return match_fence(line, &unused) || match_heading(line, &level, &unused) ||
         match_unordered(line, &unused) || match_ordered(line, &unused) ||
         match_quote(line, &unused) || is_table_line(line);
}

// The separator row: per column, dashes with optional leading and
// trailing colons. At least one dash per cell.
bool match_separator(std::string_view line, std::vector<CellAlign>* aligns) {
  const std::vector<std::string> cells = split_table_cells(line);
  if (cells.empty()) {
    return false;
  }
  std::vector<CellAlign> result;
  result.reserve(cells.size());
  for (const std::string& cell : cells) {
    const std::string_view view = cell;
    if (view.empty()) {
      return false;
    }
    const bool left = view.front() == ':';
    const bool right = view.back() == ':';
    const usize dash_begin = left ? 1 : 0;
    const usize dash_end = view.size() - (right ? 1 : 0);
    if (dash_end <= dash_begin) {
      return false;
    }
    for (usize i = dash_begin; i < dash_end; i++) {
      if (view[i] != '-') {
        return false;
      }
    }
    using enum CellAlign;
    result.push_back(left && right ? Center
                     : right       ? Right
                     : left        ? Left
                                   : None);
  }
  *aligns = std::move(result);
  return true;
}

// Splits one table line: the leading and trailing pipes are
// delimiters, and a pipe inside a code span or after a backslash is
// cell text. The pipe escape itself is left for the inline renderer,
// which already turns `\|` into `|`.
std::vector<std::string> split_table_cells_impl(std::string_view line) {
  std::string_view view = trim(line);
  usize begin = 0;
  usize end = view.size();
  if (!view.empty() && view.front() == '|') {
    begin = 1;
  }
  if (end > begin && view.back() == '|') {
    end -= 1;
  }
  std::vector<std::string> cells;
  std::string cell;
  bool in_code = false;
  bool escaped = false;
  for (usize index = begin; index < end; index++) {
    const char c = view[index];
    if (escaped) {
      cell += c;
      escaped = false;
      continue;
    }
    if (c == '\\') {
      cell += c;
      escaped = true;
      continue;
    }
    if (c == '`') {
      in_code = !in_code;
      cell += c;
      continue;
    }
    if (c == '|' && !in_code) {
      cells.emplace_back(trim(cell));
      cell.clear();
      continue;
    }
    cell += c;
  }
  cells.emplace_back(trim(cell));
  return cells;
}

}  // namespace

std::vector<std::string> split_table_cells(std::string_view line) {
  return split_table_cells_impl(line);
}

std::string escape_html(std::string_view text) {
  std::string out;
  out.reserve(text.size() + 16);
  for (const char c : text) {
    switch (c) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      default: out += c;
    }
  }
  return out;
}

std::string escape_attribute(std::string_view text) {
  std::string out;
  out.reserve(text.size() + 16);
  for (const char c : text) {
    switch (c) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      default: out += c;
    }
  }
  return out;
}

namespace {

std::vector<std::string_view> split_lines(std::string_view text) {
  // Views into the source: the parse only materializes the strings a
  // block keeps, so a file is never copied line by line.
  std::vector<std::string_view> lines;
  usize begin = 0;
  while (begin < text.size()) {
    usize end = begin;
    while (end < text.size() && text[end] != '\n') {
      end++;
    }
    std::string_view line = text.substr(begin, end - begin);
    // Drop CR so a CRLF source parses the same as an LF source.
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    lines.push_back(line);
    begin = end < text.size() ? end + 1 : end;
  }
  return lines;
}

usize line_number(usize index) {
  return index + 1;
}

Block make_heading(usize line, i32 level, std::string text) {
  Block block;
  block.type = BlockType::Heading;
  block.line = line;
  block.level = level;
  block.text = std::move(text);
  return block;
}

Block make_paragraph(usize line, std::string text) {
  Block block;
  block.type = BlockType::Paragraph;
  block.line = line;
  block.text = std::move(text);
  return block;
}

Block make_code(usize line, std::string language, std::string text) {
  Block block;
  block.type = BlockType::Code;
  block.line = line;
  block.language = std::move(language);
  block.text = std::move(text);
  return block;
}

Block make_blockquote(usize line, std::string text) {
  Block block;
  block.type = BlockType::Blockquote;
  block.line = line;
  block.text = std::move(text);
  return block;
}

// A task list item starts with `[ ]`, `[x]`, or `[X]`, followed by a space
// or the end of the text. Returns the text after the marker.
bool match_task_marker(std::string_view item,
                       TaskState* state,
                       std::string* rest) {
  if (item.size() < 3) {
    return false;
  }
  if (item[0] != '[' || item[2] != ']') {
    return false;
  }
  const char mark = item[1];
  if (mark == ' ') {
    *state = TaskState::Todo;
  } else if (mark == 'x' || mark == 'X') {
    *state = TaskState::Done;
  } else {
    return false;
  }
  if (item.size() > 3 && item[3] != ' ') {
    return false;
  }
  *rest = std::string(trim(item.substr(3)));
  return true;
}

Block make_list(usize line, bool ordered, std::vector<std::string> items) {
  Block block;
  block.type = BlockType::List;
  block.line = line;
  block.ordered = ordered;
  std::vector<TaskState> tasks(items.size(), TaskState::None);
  bool any_task = false;
  for (usize i = 0; i < items.size(); i++) {
    TaskState state = TaskState::None;
    std::string rest;
    if (match_task_marker(items[i], &state, &rest)) {
      items[i] = std::move(rest);
      tasks[i] = state;
      any_task = true;
    }
  }
  if (any_task) {
    block.item_tasks = std::move(tasks);
  }
  block.items = std::move(items);
  return block;
}

Block make_table(usize line,
                 std::vector<std::vector<std::string>> rows,
                 std::vector<CellAlign> aligns) {
  Block block;
  block.type = BlockType::Table;
  block.line = line;
  block.rows = std::move(rows);
  block.aligns = std::move(aligns);
  return block;
}

}  // namespace

base::Result<Blocks, std::string> parse_markdown(std::string_view source) {
  const std::vector<std::string_view> lines = split_lines(source);
  Blocks blocks;
  usize index = 0;
  while (index < lines.size()) {
    const std::string_view line = lines[index];
    const std::string_view view = trim(line);
    if (view.empty()) {
      index++;
      continue;
    }

    std::string info;
    if (match_fence(line, &info)) {
      const usize start = line_number(index);
      index++;
      std::string body;
      bool closed = false;
      while (index < lines.size()) {
        if (starts_with(trim(lines[index]), "```")) {
          closed = true;
          index++;
          break;
        }
        if (!body.empty()) {
          body += '\n';
        }
        body += lines[index];
        index++;
      }
      if (!closed) {
        return base::make_err(std::to_string(start) +
                              ": the code fence is never closed");
      }
      blocks.push_back(make_code(start, info, std::move(body)));
      continue;
    }

    i32 level = 0;
    std::string heading;
    if (match_heading(line, &level, &heading)) {
      blocks.push_back(
          make_heading(line_number(index), level, std::move(heading)));
      index++;
      continue;
    }

    std::string quote;
    if (match_quote(line, &quote)) {
      const usize start = line_number(index);
      std::string joined;
      while (index < lines.size()) {
        std::string part;
        if (!match_quote(lines[index], &part)) {
          break;
        }
        if (!joined.empty()) {
          joined += ' ';
        }
        joined += part;
        index++;
      }
      blocks.push_back(make_blockquote(start, std::move(joined)));
      continue;
    }

    std::string item;
    bool unordered = false;
    bool ordered = false;
    if (match_unordered(line, &item)) {
      unordered = true;
    } else if (match_ordered(line, &item)) {
      ordered = true;
    }
    if (unordered || ordered) {
      const usize start = line_number(index);
      std::vector<std::string> items;
      while (index < lines.size()) {
        const std::string_view current = lines[index];
        std::string current_item;
        if (unordered ? match_unordered(current, &current_item)
                      : match_ordered(current, &current_item)) {
          items.push_back(std::move(current_item));
          index++;
          continue;
        }
        if (starts_with(lines[index], "  ") && !items.empty()) {
          items.back() += ' ';
          items.back() += trim(lines[index]);
          index++;
          continue;
        }
        break;
      }
      blocks.push_back(make_list(start, ordered, std::move(items)));
      continue;
    }

    if (is_table_line(line)) {
      const usize start = line_number(index);
      std::vector<std::string_view> rows;
      usize end = index;
      while (end < lines.size() && is_table_line(lines[end])) {
        rows.push_back(lines[end]);
        end++;
      }
      std::vector<CellAlign> aligns;
      if (rows.size() >= 2 && match_separator(trim(rows[1]), &aligns)) {
        std::vector<std::vector<std::string>> parsed_rows;
        parsed_rows.push_back(split_table_cells(rows[0]));
        const usize width = parsed_rows[0].size();
        for (usize row = 2; row < rows.size(); row++) {
          std::vector<std::string> cells = split_table_cells(rows[row]);
          if (cells.size() != width) {
            return base::make_err(
                std::to_string(start + row) + ": table row has " +
                std::to_string(cells.size()) + " columns, expected " +
                std::to_string(width));
          }
          parsed_rows.push_back(std::move(cells));
        }
        blocks.push_back(
            make_table(start, std::move(parsed_rows), std::move(aligns)));
        index = end;
        continue;
      }
      // Not a table: the lines read as one paragraph, the same as any
      // block the subset does not know how to delimit.
      std::string joined;
      for (const std::string_view row : rows) {
        if (!joined.empty()) {
          joined += ' ';
        }
        joined += trim(row);
      }
      blocks.push_back(make_paragraph(start, std::move(joined)));
      index = end;
      continue;
    }

    const usize start = line_number(index);
    std::string joined;
    while (index < lines.size() && !is_block_start(lines[index])) {
      if (!joined.empty()) {
        joined += ' ';
      }
      joined += trim(lines[index]);
      index++;
    }
    blocks.push_back(make_paragraph(start, std::move(joined)));
  }
  return base::make_ok(std::move(blocks));
}

namespace {

std::string resolve_url(ResolveLink resolve,
                        void* resolve_context,
                        std::string_view url) {
  if (resolve == nullptr) {
    return std::string(url);
  }
  return resolve(url, resolve_context);
}

void append_inline_html(std::string& out,
                        const std::vector<text::InlineNode>& nodes,
                        ResolveLink resolve,
                        void* resolve_context) {
  for (const text::InlineNode& node : nodes) {
    switch (node.kind) {
      case text::InlineKind::Text: out += escape_html(node.text); break;
      case text::InlineKind::Code:
        out += "<code>";
        out += escape_html(node.text);
        out += "</code>";
        break;
      case text::InlineKind::Strong:
        out += "<strong>";
        append_inline_html(out, node.children, resolve, resolve_context);
        out += "</strong>";
        break;
      case text::InlineKind::Em:
        out += "<em>";
        append_inline_html(out, node.children, resolve, resolve_context);
        out += "</em>";
        break;
      case text::InlineKind::Link:
        out += "<a href=\"";
        out +=
            escape_attribute(resolve_url(resolve, resolve_context, node.url));
        out += "\">";
        append_inline_html(out, node.children, resolve, resolve_context);
        out += "</a>";
        break;
    }
  }
}

}  // namespace

std::string render_inline(std::string_view source,
                          ResolveLink resolve,
                          void* resolve_context) {
  const std::vector<text::InlineNode> nodes = ::text::parse_inline(source);
  std::string out;
  out.reserve(source.size() + 32);
  append_inline_html(out, nodes, resolve, resolve_context);
  return out;
}
}  // namespace ssg
