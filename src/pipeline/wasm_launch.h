// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <string>
#include <string_view>

#include "diag/bag.h"
#include "fpag/base/result.h"

namespace pipeline {

// A wasm module cannot be exec'd; it runs through a JavaScript engine.
// The embedded shim is the WASI host the module meets.
struct WasmLaunch {
  std::string interpreter;
  std::string shim_path;
};

// Whether `executable` resolves on PATH.
bool on_path(std::string_view executable);

// Finds node or bun on PATH and writes the embedded WASI shim into `dir`.
// Reports PipelineWasmInterpreterUnavailable when no interpreter answers.
base::Result<WasmLaunch, diag::Reported> prepare_wasm_launch(
    std::string_view dir,
    diag::DiagBag& bag);

}  // namespace pipeline
