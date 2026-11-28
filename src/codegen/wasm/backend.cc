// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "codegen/wasm/backend.h"

#include <utility>
#include <vector>

#include "codegen/backend.h"
#include "codegen/capability.h"
#include "codegen/target.h"
#include "codegen/wasm/emit.h"

namespace codegen::wasm {

bool Wasm::supports(codegen::OutputKind kind, const codegen::Target& target) {
  return codegen::supports(ID, kind, target);
}

base::Result<std::vector<u8>, codegen::EmitError> Wasm::emit(
    codegen::EmitRequest request) {
  if (!supports(request.kind, request.target)) {
    return base::make_err(codegen::EmitError::Unsupported);
  }
  // A release build arrives with the pipeline's IR passes already run,
  // so there is nothing left to refuse here; the flag is the
  // pipeline's, not the emitter's.
  return emit_module(std::move(request));
}

}  // namespace codegen::wasm
