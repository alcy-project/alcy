// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <array>
#include <optional>
#include <string_view>

#include "fpag/base/numeric.h"
#include "opt/features.h"

namespace opt {

// How much optimization a build requests. The spellings are the level
// names the LLVM pipeline takes (`o0` through `o3`, `os`, `oz`), kept
// backend-neutral here: `o0` turns every middle end off, and each
// backend maps the remaining levels onto its own pipeline in its
// capability table.
// NOLINTNEXTLINE(readability-identifier-naming)
enum class OptLevel : u8 {
  // NOLINTNEXTLINE(readability-identifier-naming)
  O0,
  // NOLINTNEXTLINE(readability-identifier-naming)
  O1,
  // NOLINTNEXTLINE(readability-identifier-naming)
  O2,
  // NOLINTNEXTLINE(readability-identifier-naming)
  O3,
  // NOLINTNEXTLINE(readability-identifier-naming)
  Os,
  // NOLINTNEXTLINE(readability-identifier-naming)
  Oz,
};

// The spelling a profile key or a CLI flag takes for a level, and the
// reverse.
std::optional<OptLevel> opt_level_from_name(std::string_view name);
std::string_view opt_level_name(OptLevel level);

// One feature override, resolved later against a profile's defaults.
struct OptOverride {
  Feature feature;
  bool on;
  bool operator==(const OptOverride&) const = default;
};

// The resolved optimizer configuration for one compilation. Only the
// CLI and profile layers translate names into this struct; the pipeline,
// the optimizer, and the backends see nothing but typed values.
struct OptimizationOptions {
  bool enabled = false;
  std::array<bool, FEATURE_COUNT> features{};

  bool operator[](Feature feature) const {
    if (!enabled) {
      return false;
    }
    return features[static_cast<u32>(feature)];
  }

  bool operator==(const OptimizationOptions&) const = default;
};

// Defaults for a built-in profile. Release turns the standard feature
// set on; debug turns it off, matching the opt-level split (`o0`
// against every other level).
OptimizationOptions default_options(bool release);

}  // namespace opt
