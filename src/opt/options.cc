// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "opt/options.h"

#include <optional>
#include <string_view>

#include "opt/features.h"

namespace opt {

std::optional<OptLevel> opt_level_from_name(std::string_view name) {
  if (name == "o0") {
    return OptLevel::O0;
  }
  if (name == "o1") {
    return OptLevel::O1;
  }
  if (name == "o2") {
    return OptLevel::O2;
  }
  if (name == "o3") {
    return OptLevel::O3;
  }
  if (name == "os") {
    return OptLevel::Os;
  }
  if (name == "oz") {
    return OptLevel::Oz;
  }
  return std::nullopt;
}

std::string_view opt_level_name(OptLevel level) {
  switch (level) {
    case OptLevel::O0: return "o0";
    case OptLevel::O1: return "o1";
    case OptLevel::O2: return "o2";
    case OptLevel::O3: return "o3";
    case OptLevel::Os: return "os";
    case OptLevel::Oz: return "oz";
  }
  return "o0";
}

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
