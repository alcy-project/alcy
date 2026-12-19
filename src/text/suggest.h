// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <optional>
#include <span>
#include <string_view>

#include "fpag/base/numeric.h"

namespace text {

// "Did you mean" matching for a misspelled name. Pure and infallible:
// no I/O and no configuration, so a caller computes a candidate on an
// error path and renders it.
//
// Matching is two mechanisms in one ranking. An affix match - the input
// is a prefix or a suffix of the candidate, or the other way round -
// catches a truncated or over-specified name (`trace` for `time-trace`,
// `output-file` for `output`). Anything else needs a small
// Damerau-Levenshtein distance, which catches a transposition along with
// the usual substitutions and edits.
bool is_affix_match(std::string_view input, std::string_view candidate);

// Damerau-Levenshtein distance with adjacent transposition, over bytes.
// The names it compares are ASCII; anything else passes through
// untouched and simply measures far.
usize edit_distance(std::string_view a, std::string_view b);

// The closest candidate to the input, or nothing when every candidate
// is an affix miss beyond the distance threshold. Deterministic: affix
// matches first, then smaller distance, then shorter name, then lexical
// order. Borrows the candidates.
std::optional<std::string_view> best_match(
    std::string_view input,
    std::span<const std::string_view> candidates);

}  // namespace text
