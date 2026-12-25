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
// Matching is two mechanisms in one ranking. The Damerau-Levenshtein
// distance ranks first, which catches a transposition along with the
// usual substitutions and edits. An affix match - the input is a
// prefix or a suffix of the candidate, or the other way round - ranks
// second and stands outside the distance threshold, so it catches a
// truncated or over-specified name (`trace` for `time-trace`,
// `output-file` for `output`) when nothing sits closer.
bool is_affix_match(std::string_view input, std::string_view candidate);

// Damerau-Levenshtein distance with adjacent transposition, over bytes.
// The names it compares are ASCII; anything else passes through
// untouched and simply measures far.
usize edit_distance(std::string_view a, std::string_view b);

// The closest candidate to the input, or nothing when every candidate
// is an affix miss beyond the distance threshold. Deterministic:
// smaller distance, then an affix match over a plain one, then shorter
// name, then lexical order. Borrows the candidates.
std::optional<std::string_view> best_match(
    std::string_view input,
    std::span<const std::string_view> candidates);

}  // namespace text
