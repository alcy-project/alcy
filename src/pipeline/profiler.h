// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <optional>
#include <string_view>

#include "fpag/base/numeric.h"

namespace pipeline {

// What captures an execution profile. `native` uses the host's profiler
// (perf on Linux, xctrace on macOS); `wasm` uses the JavaScript engine's
// CPU profiler. `off` is the default and adds no wrapper to a run.
enum class ProfilerKind : u8 {
  Off,
  Native,
  Wasm,
};

std::optional<ProfilerKind> profiler_from_name(std::string_view name);
std::string_view profiler_name(ProfilerKind kind);

}  // namespace pipeline
