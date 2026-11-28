// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "fpag/base/numeric.h"
#include "profile/folded.h"

namespace profile {

// Writes the folded stacks as an uncompressed pprof profile. String
// table indices are stable across runs so the bytes are reproducible.
std::vector<u8> write_pprof(const FoldedStacks& stacks);

// Writes a self-contained SVG flamegraph. The layout merges frames by
// stack and sizes each rectangle by the sample count beneath it.
std::string write_flamegraph(const FoldedStacks& stacks,
                             std::string_view title);

}  // namespace profile
