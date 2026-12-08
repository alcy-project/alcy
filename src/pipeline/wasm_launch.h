// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <string_view>

namespace pipeline {

// A wasm artifact has no exec image: wasmtime is the host that runs it,
// whether the artifact is a preview1 module or a component. The binary
// is looked up on PATH, so a missing one is refused before a build pays
// for anything.
//
// Whether `executable` resolves on PATH.
bool on_path(std::string_view executable);

}  // namespace pipeline
