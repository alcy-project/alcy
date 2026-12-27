// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <span>
#include <string_view>

#include "fpag/base/numeric.h"

namespace target {

// One CPU feature a build can promise the code it emits may use. The
// gate reads the name (`target.has("avx2")`), the manifest declares
// the set, and each backend reads the same table to decide what the
// promise means for the code it writes.
struct Feature {
  // The spelling the gate, the manifest, and the CLI all use.
  std::string_view name;
  // The arch the feature belongs to: a feature declared on a build for
  // another arch is refused rather than quietly ignored.
  std::string_view arch;
};

// Every feature the toolchain knows, per arch. `sse2` and `neon` are
// the baseline each arch's emitter already writes for, so they are
// listed (a manifest may name them) but carry no codegen meaning.
extern const std::span<const Feature> KNOWN_FEATURES;

// The feature the arch's codegen assumes without a declaration: the
// one a `target.has(...)` gate is true for on every build of that
// arch. Null for an arch with no features.
std::string_view baseline_feature(std::string_view arch);

// The features this arch names, in declaration order for diagnostics.
std::span<const Feature> arch_features(std::string_view arch);

const Feature* find_feature(std::string_view name);

}  // namespace target
