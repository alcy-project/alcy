// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <array>

#include "opt/features.h"

namespace opt {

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
// set on; debug turns it off, matching the existing `--optimize` split.
OptimizationOptions default_options(bool release);

}  // namespace opt
