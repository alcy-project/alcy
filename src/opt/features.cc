// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "opt/features.h"

#include <optional>
#include <string_view>

namespace opt {

std::optional<Feature> feature_from_name(std::string_view name) {
  for (u32 i = 0; i < FEATURE_COUNT; ++i) {
    if (FEATURES[i].spelling == name) {
      return static_cast<Feature>(i);
    }
  }
  return std::nullopt;
}

}  // namespace opt
