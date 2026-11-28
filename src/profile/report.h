// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "fpag/base/numeric.h"
#include "profile/folded.h"

namespace profile {

// One allocation site: the folded stack from root to leaf, the bytes it
// allocated, and how many allocations it saw.
struct AllocationSite {
  std::string frames;
  u64 bytes = 0;
  u64 objects = 0;
};

using AllocationProfile = std::vector<AllocationSite>;

// Writes the folded stacks as an uncompressed pprof profile. String
// table indices are stable across runs so the bytes are reproducible.
std::vector<u8> write_pprof(const FoldedStacks& stacks);

// Writes a self-contained SVG flamegraph. The layout merges frames by
// stack and sizes each rectangle by the sample count beneath it.
std::string write_flamegraph(const FoldedStacks& stacks,
                             std::string_view title);

// Allocation profiles use the same string table and folded stacks, but
// carry alloc_objects and alloc_space as their sample types.
std::vector<u8> write_pprof(const AllocationProfile& profile);
std::string to_text(const AllocationProfile& profile);
std::string write_flamegraph(const AllocationProfile& profile,
                             std::string_view title);

}  // namespace profile
