// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include "diag/bag.h"
#include "diag/diagnostic.h"
#include "diag/span.h"
#include "i18n/messages.h"

namespace diag {

// Emits `Key` with `id`, `span` and `args` (forwarded to the catalog
// format). When `candidate` holds a spelling, attaches a quick-fix
// that rewrites `edit_span` to it, worded by the `DidYouMean`
// suggestion key; otherwise the diagnostic is plain. `span` is where
// the diagnostic points, `edit_span` where the fix applies; the two
// differ when the diagnostic covers more than the name, as a path
// covers its segments.
template <i18n::Key K, i18n::Key DidYouMean, DiagnosticId Id, typename... Args>
u32 emit_did_you_mean(DiagBag& bag,
                      Id id,
                      Span span,
                      std::optional<std::string_view> candidate,
                      Span edit_span,
                      Args&&... args) {
  if (!candidate.has_value()) {
    return bag.emit<K>(id, span, std::forward<Args>(args)...);
  }
  const TextEdit edit{.span = edit_span, .replacement = *candidate};
  DiagnosticBuilder builder =
      bag.build<K>(id, span, std::forward<Args>(args)...);
  builder.suggestion<DidYouMean>(
      FixKind::QuickFix, Applicability::MaybeIncorrect,
      std::span<const TextEdit>{&edit, 1}, *candidate);
  return builder.emit();
}

}  // namespace diag
