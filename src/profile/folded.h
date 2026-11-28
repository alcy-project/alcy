// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "fpag/base/numeric.h"
#include "fpag/base/result.h"

namespace profile {

// One stack and the number of samples that named it. A stack is
// semicolon-separated from root to leaf; the two writers share this
// shape so a new capture backend only has to produce it.
struct FoldedStack {
  std::string frames;
  u64 count = 0;
};

using FoldedStacks = std::vector<FoldedStack>;

// A capture parser's failure: the bytes did not name any samples.
struct FoldedError {
  std::string message;
};

using FoldedResult = base::Result<FoldedStacks, FoldedError>;

// Parses `perf script` output. Frames are printed leaf first, so a
// sample's frames are reversed before joining them root first.
FoldedResult from_perf_script(std::string_view text);

// Parses a Node/Bun `.cpuprofile` document. `samples` names leaf node
// ids; the parent links in `nodes` give the rest of each stack.
FoldedResult from_cpuprofile(std::string_view json);

// Parses the frame names from an xctrace XML export. Consecutive frame
// elements form one stack.
FoldedResult from_xctrace_xml(std::string_view xml);

// Merges equal stacks and writes the canonical text form.
std::string to_text(const FoldedStacks& stacks);

}  // namespace profile
