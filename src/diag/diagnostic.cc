// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "diag/diagnostic.h"

#include <optional>

#include "diag/origin.h"
#include "diag/span.h"

namespace diag {

bool operator==(const Suggestion& a, const Suggestion& b) {
  if (a.message != b.message || a.edit_count != b.edit_count ||
      a.kind != b.kind || a.applicability != b.applicability) {
    return false;
  }
  for (u32 i = 0; i < a.edit_count; ++i) {
    if (!(a.edits[i] == b.edits[i])) {
      return false;
    }
  }
  return true;
}

std::optional<Span> Diagnostic::primary_text_span() const {
  if (!has_primary || primary.origin.kind != OriginKind::Text ||
      !primary.origin.storage.text.has_range) {
    return std::nullopt;
  }
  const TextOrigin& text = primary.origin.storage.text;
  return Span{text.file, text.offset, text.length};
}

const Suggestion* Diagnostic::first_suggestion() const {
  return suggestion_count == 0 ? nullptr : suggestions;
}

}  // namespace diag
