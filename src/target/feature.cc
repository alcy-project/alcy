// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "target/feature.h"

#include <cstddef>
#include <optional>
#include <span>
#include <string_view>

namespace target {

namespace {

// The list is sorted by arch so `arch_features` can slice it; the arch
// names are the `Descriptor::arch` spellings the target table uses.
constexpr Feature FEATURE_TABLE[] = {
    {"sse2", "x86_64"}, {"avx", "x86_64"},   {"avx2", "x86_64"},
    {"fma", "x86_64"},  {"neon", "aarch64"}, {"sve", "aarch64"},
};

}  // namespace

const std::span<const Feature> KNOWN_FEATURES = FEATURE_TABLE;

std::string_view baseline_feature(std::string_view arch) {
  if (arch == "x86_64") {
    return "sse2";
  }
  if (arch == "aarch64") {
    return "neon";
  }
  return {};
}

std::span<const Feature> arch_features(std::string_view arch) {
  usize first = 0;
  while (first < std::size(FEATURE_TABLE) &&
         FEATURE_TABLE[first].arch != arch) {
    ++first;
  }
  usize end = first;
  while (end < std::size(FEATURE_TABLE) && FEATURE_TABLE[end].arch == arch) {
    ++end;
  }
  return std::span<const Feature>(FEATURE_TABLE + first, end - first);
}

const Feature* find_feature(std::string_view name) {
  for (const Feature& feature : FEATURE_TABLE) {
    if (feature.name == name) {
      return &feature;
    }
  }
  return nullptr;
}

}  // namespace target
