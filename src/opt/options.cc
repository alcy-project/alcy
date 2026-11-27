// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "opt/options.h"

#include "opt/features.h"

namespace opt {

OptimizationOptions default_options(bool release) {
  OptimizationOptions options;
  options.enabled = release;
  for (u32 i = 0; i < FEATURE_COUNT; ++i) {
    options.features[i] =
        release ? FEATURES[i].release_default : FEATURES[i].debug_default;
  }
  return options;
}

}  // namespace opt
