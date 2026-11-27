// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <array>
#include <optional>
#include <string_view>

#include "fpag/base/numeric.h"

namespace opt {

// One entry per row of features.def. The enum ordinal, the metadata
// table, and the CLI spelling are all generated from that single list.
enum class Feature : u8 {
#define ALCY_OPT_FEATURE(name, spelling, debug_default, release_default, help) \
  name,
#include "opt/features.def"
#undef ALCY_OPT_FEATURE
  Count,
};

inline constexpr u32 FEATURE_COUNT = static_cast<u32>(Feature::Count);

struct FeatureInfo {
  std::string_view spelling;
  bool debug_default;
  bool release_default;
  std::string_view help;
};

inline constexpr std::array<FeatureInfo, FEATURE_COUNT> FEATURES{{
#define ALCY_OPT_FEATURE(name, spelling, debug_default, release_default, help) \
  {spelling, debug_default, release_default, help},
#include "opt/features.def"
#undef ALCY_OPT_FEATURE
}};

// Names use the CLI spelling (lower case, dashes). An unknown name has
// no feature; callers report it through their own diagnostic path.
std::optional<Feature> feature_from_name(std::string_view name);

}  // namespace opt
