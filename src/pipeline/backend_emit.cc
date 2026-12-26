// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pipeline/backend_emit.h"

#include <utility>
#include <vector>

#include "codegen/backend.h"
#include "codegen/capability.h"
#include "codegen/target.h"
#include "fpag/base/result.h"
#include "pipeline/emit_mode.h"

// The dispatch names every implementation the build carries and nothing
// else: a build that carries one direct architecture never includes the
// others' headers, and a build with no LLVM never includes its headers.
#if ALCY_CODEGEN_HAS_DIRECT_WASM32
#include "codegen/direct/wasm32/backend.h"
#endif
#if ALCY_CODEGEN_HAS_DIRECT_X86_64
#include "codegen/direct/x86_64/backend.h"
#endif
#if ALCY_CODEGEN_HAS_DIRECT_RISCV64
#include "codegen/direct/riscv64/backend.h"
#endif
#if ALCY_CODEGEN_HAS_DIRECT_AARCH64
#include "codegen/direct/aarch64/backend.h"
#endif
#if ALCY_BACKEND_LLVM
#include "codegen/llvm/emit.h"
#endif

namespace pipeline {

bool backend_supports(codegen::Backend backend,
                      codegen::OutputKind kind,
                      const codegen::Target& target) {
  // Availability and capability live in one table: an implementation this
  // binary did not compile cannot answer, and neither can one whose rules
  // refuse this target or output kind.
  return codegen::is_available(backend, target) &&
         codegen::supports(backend, kind, target);
}

bool backend_writes_final_module(codegen::Backend backend,
                                 const codegen::Target& target) {
  return backend_supports(backend, codegen::OutputKind::Module, target);
}

codegen::OutputKind output_kind_for(EmitMode mode,
                                    const codegen::Target& target) {
  switch (mode) {
    case EmitMode::Executable:
      return target.is_wasm() ? codegen::OutputKind::Module
                              : codegen::OutputKind::Object;
    case EmitMode::Object: return codegen::OutputKind::Object;
    case EmitMode::Asm: return codegen::OutputKind::Assembly;
    case EmitMode::LlvmIr: return codegen::OutputKind::Text;
    case EmitMode::LlvmBitcode: return codegen::OutputKind::Bitcode;
    case EmitMode::Ir:
    case EmitMode::IrBinary:
      // The pipeline writes these itself and never consults a backend;
      // the answer only keeps the selection total.
      return codegen::OutputKind::Object;
  }
  return codegen::OutputKind::Object;
}

codegen::Backend select_backend(const codegen::Target& target,
                                codegen::OutputKind kind,
                                bool optimize) {
  return codegen::select_backend(target, kind, optimize);
}

base::Result<std::vector<std::vector<u8>>, codegen::EmitError>
emit_artifacts_with_backend(codegen::Backend backend,
                            codegen::EmitRequest request) {
  const codegen::Target target = request.target;
  switch (backend) {
    case codegen::Backend::None:
      return base::make_err(codegen::EmitError::Unsupported);
    case codegen::Backend::Llvm:
#if ALCY_BACKEND_LLVM
      return codegen::emit_artifacts_with<codegen::llvm::Llvm>(
          std::move(request));
#else
      return base::make_err(codegen::EmitError::Unsupported);
#endif
    case codegen::Backend::Direct:
      switch (codegen::target_arch(target)) {
        case codegen::TargetArch::Wasm32:
#if ALCY_CODEGEN_HAS_DIRECT_WASM32
          return codegen::emit_artifacts_with<codegen::direct::wasm32::Wasm>(
              std::move(request));
#else
          return base::make_err(codegen::EmitError::Unsupported);
#endif
        case codegen::TargetArch::X86_64:
#if ALCY_CODEGEN_HAS_DIRECT_X86_64
          return codegen::emit_artifacts_with<codegen::direct::x86_64::X8664>(
              std::move(request));
#else
          return base::make_err(codegen::EmitError::Unsupported);
#endif
        case codegen::TargetArch::Riscv64:
#if ALCY_CODEGEN_HAS_DIRECT_RISCV64
          return codegen::emit_artifacts_with<
              codegen::direct::riscv64::Riscv64>(std::move(request));
#else
          return base::make_err(codegen::EmitError::Unsupported);
#endif
        case codegen::TargetArch::Aarch64:
#if ALCY_CODEGEN_HAS_DIRECT_AARCH64
          return codegen::emit_artifacts_with<
              codegen::direct::aarch64::Aarch64>(std::move(request));
#else
          return base::make_err(codegen::EmitError::Unsupported);
#endif
        case codegen::TargetArch::Arm:
        case codegen::TargetArch::X86_32:
        case codegen::TargetArch::Unknown:
          return base::make_err(codegen::EmitError::Unsupported);
      }
      return base::make_err(codegen::EmitError::Unsupported);
  }
  return base::make_err(codegen::EmitError::Unsupported);
}

base::Result<std::vector<u8>, codegen::EmitError> emit_with_backend(
    codegen::Backend backend,
    codegen::EmitRequest request) {
  // Every backend answers the artifact form first; a single-artifact
  // backend wraps its one blob in the shared helper. Taking that blob
  // here keeps the dispatch on architecture in one place.
  base::Result<std::vector<std::vector<u8>>, codegen::EmitError> artifacts =
      emit_artifacts_with_backend(backend, std::move(request));
  if (artifacts.is_err()) {
    return base::make_err(std::move(artifacts).unwrap_err());
  }
  std::vector<std::vector<u8>> parts = std::move(artifacts).unwrap();
  return base::make_ok(std::move(parts.front()));
}

}  // namespace pipeline
