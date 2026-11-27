// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pipeline/profiler.h"

#include <optional>
#include <string_view>

namespace pipeline {

std::optional<ProfilerKind> profiler_from_name(std::string_view name) {
  if (name == "off") {
    return ProfilerKind::Off;
  }
  if (name == "native") {
    return ProfilerKind::Native;
  }
  if (name == "wasm") {
    return ProfilerKind::Wasm;
  }
  return std::nullopt;
}

std::string_view profiler_name(ProfilerKind kind) {
  switch (kind) {
    case ProfilerKind::Off: return "off";
    case ProfilerKind::Native: return "native";
    case ProfilerKind::Wasm: return "wasm";
  }
  return "off";
}

}  // namespace pipeline
