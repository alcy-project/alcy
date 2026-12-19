// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pkg/toml_span.h"

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diag/span.h"
#include "source/source.h"
#include "text/utf8.h"

namespace pkg {

namespace {

u32 line_col_to_offset(std::string_view bytes, u32 line, u32 column) {
  u32 offset = 0;
  for (u32 current = 1; current < line && offset < bytes.size(); ++offset) {
    if (bytes[offset] == '\n' ||
        (bytes[offset] == '\r' &&
         (offset + 1 == bytes.size() || bytes[offset + 1] != '\n'))) {
      ++current;
    }
  }
  if (column <= 1) {
    return offset;
  }
  u32 line_end = offset;
  while (line_end < bytes.size() && bytes[line_end] != '\n' &&
         bytes[line_end] != '\r') {
    ++line_end;
  }
  for (u32 remaining = column - 1; remaining > 0; --remaining) {
    if (offset >= line_end) {
      return line_end;
    }
    const text::Utf8Scalar scalar = text::decode_utf8(bytes, offset);
    offset += scalar.length;
  }
  return offset;
}

std::optional<std::pair<u32, u32>> find_key(std::string_view bytes,
                                            std::string_view key,
                                            const toml::source_region& region,
                                            const TomlSpanCache* cache) {
  const u32 value_offset = toml_span(bytes, {}, region, cache).offset;
  u32 line_start = value_offset;
  while (line_start > 0 && bytes[line_start - 1] != '\n' &&
         bytes[line_start - 1] != '\r') {
    --line_start;
  }
  const std::string_view prefix =
      bytes.substr(line_start, value_offset - line_start);
  const auto matches =
      [&prefix](
          std::string_view candidate) -> std::optional<std::pair<u32, u32>> {
    for (usize at = 0; at + candidate.size() <= prefix.size(); ++at) {
      if (prefix.substr(at, candidate.size()) != candidate) {
        continue;
      }
      if (at > 0 && prefix[at - 1] != ' ' && prefix[at - 1] != '\t') {
        continue;
      }
      usize after = at + candidate.size();
      while (after < prefix.size() &&
             (prefix[after] == ' ' || prefix[after] == '\t')) {
        ++after;
      }
      if (after < prefix.size() && prefix[after] == '=') {
        return std::pair{static_cast<u32>(at),
                         static_cast<u32>(candidate.size())};
      }
    }
    return std::nullopt;
  };
  if (const auto found = matches(key)) {
    return std::pair{line_start + found->first, found->second};
  }
  const std::string double_quoted = "\"" + std::string(key) + "\"";
  if (const auto found = matches(double_quoted)) {
    return std::pair{line_start + found->first, found->second};
  }
  const std::string single_quoted = "'" + std::string(key) + "'";
  if (const auto found = matches(single_quoted)) {
    return std::pair{line_start + found->first, found->second};
  }
  return std::nullopt;
}

}  // namespace

TomlSpanCache::TomlSpanCache(std::string_view bytes, source::FileId file)
    : bytes_(bytes), file_(file) {
  line_starts_.push_back(0);
  for (usize at = 0; at < bytes_.size(); ++at) {
    if (bytes_[at] == '\n') {
      // A CRLF pair is one terminator, and the walk that answers a column
      // stops at the carriage return, so the line ends there.
      line_ends_.push_back(at > 0 && bytes_[at - 1] == '\r'
                               ? static_cast<u32>(at - 1)
                               : static_cast<u32>(at));
      line_starts_.push_back(static_cast<u32>(at + 1));
    } else if (bytes_[at] == '\r' &&
               (at + 1 == bytes_.size() || bytes_[at + 1] != '\n')) {
      line_ends_.push_back(static_cast<u32>(at));
      line_starts_.push_back(static_cast<u32>(at + 1));
    }
  }
  line_ends_.push_back(static_cast<u32>(bytes_.size()));
}

u32 TomlSpanCache::line_start(u32 line) const {
  if (line == 0) {
    return 0;
  }
  const usize index = line - 1;
  return index < line_starts_.size() ? line_starts_[index]
                                     : static_cast<u32>(bytes_.size());
}

u32 TomlSpanCache::line_end(u32 line) const {
  const usize index = line - 1;
  return index < line_ends_.size() ? line_ends_[index]
                                   : static_cast<u32>(bytes_.size());
}

u32 TomlSpanCache::offset_of(u32 line, u32 column) const {
  const u32 base = line_start(line);
  if (column <= 1) {
    return base;
  }
  const u32 end = line_end(line);
  u32 offset = base;
  u32 remaining = column - 1;
  if (memo_.valid && memo_.line == line && memo_.column <= column) {
    // The walk continues from where the last question on this line
    // stopped; a question before that point walks from the line's
    // first byte.
    offset = memo_.offset;
    remaining = column - memo_.column;
  }
  while (remaining > 0) {
    if (offset >= end) {
      return end;
    }
    const text::Utf8Scalar scalar = text::decode_utf8(bytes_, offset);
    offset += scalar.length;
    --remaining;
  }
  memo_ = Memo{line, column, offset, true};
  return offset;
}

diag::Span TomlSpanCache::span(const toml::source_region& region) const {
  const u32 begin = offset_of(region.begin.line, region.begin.column);
  const u32 end = offset_of(region.end.line, region.end.column);
  const u32 length = end > begin ? end - begin : 0;
  return {.file = file_, .offset = begin, .length = length};
}

diag::Span toml_span(std::string_view bytes,
                     source::FileId file,
                     const toml::source_region& region,
                     const TomlSpanCache* cache) {
  if (cache != nullptr) {
    return cache->span(region);
  }
  const u32 begin =
      line_col_to_offset(bytes, region.begin.line, region.begin.column);
  const u32 end = line_col_to_offset(bytes, region.end.line, region.end.column);
  const u32 length = end > begin ? end - begin : 0;
  return {.file = file, .offset = begin, .length = length};
}

diag::Span toml_key_span(std::string_view bytes,
                         source::FileId file,
                         const toml::key& key,
                         const toml::node& node,
                         const TomlSpanCache* cache) {
  if (const auto found = find_key(bytes, key.str(), node.source(), cache);
      found.has_value()) {
    return {.file = file, .offset = found->first, .length = found->second};
  }
  return toml_span(bytes, file, node.source(), cache);
}

}  // namespace pkg
