// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "text/suggest.h"

#include <algorithm>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "fpag/base/numeric.h"

namespace text {

bool is_affix_match(std::string_view input, std::string_view candidate) {
  return candidate.starts_with(input) || candidate.ends_with(input) ||
         input.starts_with(candidate) || input.ends_with(candidate);
}

usize edit_distance(std::string_view a, std::string_view b) {
  if (a == b) {
    return 0;
  }
  if (a.empty()) {
    return b.size();
  }
  if (b.empty()) {
    return a.size();
  }
  // Optimal string alignment: the full matrix for adjacent transposition,
  // three rows of it. The candidates are short names, so the short side
  // is a handful of bytes and even a hostile input stays linear in it.
  std::vector<usize> previous(b.size() + 1);
  std::vector<usize> current(b.size() + 1);
  std::vector<usize> before_previous(b.size() + 1);
  for (usize j = 0; j <= b.size(); ++j) {
    previous[j] = j;
  }
  for (usize i = 1; i <= a.size(); ++i) {
    current[0] = i;
    for (usize j = 1; j <= b.size(); ++j) {
      const usize substitution =
          previous[j - 1] + (a[i - 1] == b[j - 1] ? 0 : 1);
      usize best =
          std::min({previous[j] + 1, current[j - 1] + 1, substitution});
      if (i > 1 && j > 1 && a[i - 1] == b[j - 2] && a[i - 2] == b[j - 1]) {
        best = std::min(best, before_previous[j - 2] + 1);
      }
      current[j] = best;
    }
    before_previous.swap(previous);
    previous.swap(current);
  }
  return previous[b.size()];
}

std::optional<std::string_view> best_match(
    std::string_view input,
    std::span<const std::string_view> candidates) {
  if (input.empty()) {
    return std::nullopt;
  }
  std::optional<std::string_view> best;
  bool best_affix = false;
  usize best_distance = 0;
  for (const std::string_view candidate : candidates) {
    if (candidate.empty()) {
      continue;
    }
    const bool affix = is_affix_match(input, candidate);
    const usize distance = edit_distance(input, candidate);
    if (!affix) {
      // About a third of the longer name may be wrong; a short name gets
      // one edit. Anything beyond that is a different word, not a typo.
      const usize limit =
          std::max<usize>(1, std::max(input.size(), candidate.size()) / 3);
      if (distance > limit) {
        continue;
      }
    }
    // Distance ranks first: a candidate that merely extends or trims
    // the input can sit many edits away, and the word one edit off is
    // almost always the one the writer meant (`ptimize` names
    // `optimize`, not its prefix `opt`). The affix breaks ties, for
    // the truncated and over-specified names.
    const bool better =
        !best.has_value() || distance < best_distance ||
        (distance == best_distance &&
         ((affix && !best_affix) ||
          (affix == best_affix &&
           (candidate.size() < best->size() ||
            (candidate.size() == best->size() && candidate < *best)))));
    if (better) {
      best = candidate;
      best_affix = affix;
      best_distance = distance;
    }
  }
  return best;
}

}  // namespace text
