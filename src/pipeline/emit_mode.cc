// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pipeline/emit_mode.h"

#include <string_view>

namespace pipeline {

std::string_view emit_mode_spelling(EmitMode mode) {
  switch (mode) {
    case EmitMode::Executable: return "executable";
    case EmitMode::Object: return "object";
    case EmitMode::Asm: return "asm";
    case EmitMode::LlvmIr: return "llvm-ir";
    case EmitMode::LlvmBitcode: return "llvm-bc";
    case EmitMode::Ir: return "ir";
    case EmitMode::IrBinary: return "ir-bc";
  }
  return "executable";
}

}  // namespace pipeline
