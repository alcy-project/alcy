// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pipeline/call_sites.h"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "diag/render.h"
#include "diag/span.h"
#include "fpag/base/numeric.h"
#include "fpag/str/string_pool_id.h"
#include "pipeline/pipeline_context.h"
#include "source/source.h"

namespace pipeline {

std::vector<str::StringPoolId> render_instr_sites(
    PipelineContext& ctx,
    std::span<const diag::Span> spans) {
  std::vector<str::StringPoolId> out(spans.size(), str::EMPTY_STRING_ID);
  // The spans in source order, so one LineCursor answers them in a pass:
  // a position lookup walks from where the last one stopped, and a
  // per-span walk from the top of the text was the bulk of a checked
  // build's site rendering - tens of thousands of spans, each re-counted
  // every line of the file from byte zero.
  std::vector<u32> order;
  order.reserve(spans.size());
  for (u32 at = 0; at < spans.size(); ++at) {
    if (spans[at].file != source::UNKNOWN_FILE) {
      order.push_back(at);
    }
  }
  // The spans the lowering recorded are already in file-then-offset
  // order when the lowering ran in source order, which the usual build
  // does: an O(n) check keeps the O(n log n) sort off that path, and
  // the sort itself stays for the orders that need it.
  const auto by_position = [&](u32 left, u32 right) {
    if (spans[left].file != spans[right].file) {
      return spans[left].file < spans[right].file;
    }
    return spans[left].offset < spans[right].offset;
  };
  if (!std::is_sorted(order.begin(), order.end(), by_position)) {
    std::sort(order.begin(), order.end(), by_position);
  }
  diag::LineCursor cursor;
  for (const u32 at : order) {
    const diag::Span& span = spans[at];
    const std::optional<std::string_view> name = ctx.sources.name(span.file);
    const std::optional<std::string_view> bytes = ctx.sources.bytes(span.file);
    if (!name.has_value() || !bytes.has_value()) {
      continue;
    }
    const diag::LineColumn position = cursor.locate(*bytes, span.offset);
    // The site spelling is always "name:line:column": assembled in a
    // stack buffer, with the numbers through to_chars, so a span costs
    // no allocation and no format call.
    char site[256];
    char* into = site;
    const usize name_len = std::min(name->size(), sizeof(site) - 32);
    into = static_cast<char*>(std::memcpy(into, name->data(), name_len)) +
           name_len;
    *into++ = ':';
    into = std::to_chars(into, site + sizeof(site), position.line).ptr;
    *into++ = ':';
    into = std::to_chars(into, site + sizeof(site), position.column).ptr;
    const std::optional<str::StringPoolId> id = ctx.strings.intern_copied(
        std::string_view(site, static_cast<usize>(into - site)));
    out[at] = id.value_or(str::EMPTY_STRING_ID);
  }
  return out;
}

}  // namespace pipeline
