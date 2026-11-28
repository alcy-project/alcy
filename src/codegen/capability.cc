// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "codegen/capability.h"

#include <array>
#include <string_view>
#include <vector>

#include "codegen/backend.h"
#include "codegen/target.h"

namespace codegen {
namespace {

constexpr std::array<Backend, 4> K_FALLBACK_ORDER = {
    Backend::Llvm, Backend::DirectWasm, Backend::DirectX86_64,
    Backend::DirectRiscv64};

bool is_linux(const Target& target) {
  return target.triple.find("linux") != std::string::npos;
}

}  // namespace

TargetArch target_arch(const Target& target) {
  const std::string_view triple = target.triple;
  if (triple.starts_with("wasm")) {
    return TargetArch::Wasm32;
  }
  if (triple.starts_with("x86_64")) {
    return TargetArch::X86_64;
  }
  if (triple.starts_with("riscv64")) {
    return TargetArch::Riscv64;
  }
  if (triple.starts_with("aarch64") || triple.starts_with("arm64")) {
    return TargetArch::Aarch64;
  }
  return TargetArch::Unknown;
}

bool is_available(Backend backend) {
  switch (backend) {
    case Backend::None: return false;
    case Backend::Llvm:
#if ALCY_BACKEND_LLVM
      return true;
#else
      return false;
#endif
    case Backend::DirectWasm:
    case Backend::DirectX86_64:
    case Backend::DirectRiscv64: return true;
  }
  return false;
}

bool is_available(Backend backend, const Target& target) {
  if (!is_available(backend)) {
    return false;
  }
  switch (backend) {
    case Backend::None: return false;
    // LLVM resolves an unknown triple when emission starts, where an
    // unrecognized machine gets its own diagnostic; availability here
    // only asks whether the implementation is in this binary.
    case Backend::Llvm: return true;
    case Backend::DirectWasm: return target_arch(target) == TargetArch::Wasm32;
    case Backend::DirectX86_64:
      return target_arch(target) == TargetArch::X86_64;
    case Backend::DirectRiscv64:
      return target_arch(target) == TargetArch::Riscv64;
  }
  return false;
}

bool supports(Backend backend, OutputKind kind, const Target& target) {
  switch (backend) {
    case Backend::None: return false;
    case Backend::Llvm:
      // A wasm module has no textual assembly form, and a final module
      // needs a wasm linker this backend does not carry.
      return kind != OutputKind::Module &&
             (kind != OutputKind::Assembly || !target.is_wasm());
    case Backend::DirectWasm:
      return kind == OutputKind::Module && target.is_wasm();
    case Backend::DirectX86_64:
      return (kind == OutputKind::Object || kind == OutputKind::Assembly) &&
             target_arch(target) == TargetArch::X86_64 && is_linux(target);
    case Backend::DirectRiscv64:
      return (kind == OutputKind::Object || kind == OutputKind::Assembly) &&
             target_arch(target) == TargetArch::Riscv64 && is_linux(target);
  }
  return false;
}

bool can_optimize(Backend backend) {
  switch (backend) {
    case Backend::None: return false;
    case Backend::Llvm: return is_available(Backend::Llvm);
    case Backend::DirectWasm:
    case Backend::DirectX86_64:
    case Backend::DirectRiscv64:
      // The direct emitters have no middle end of their own; the
      // pipeline's IR passes are the optimizer, and they run before any
      // backend is chosen.
      return true;
  }
  return false;
}

std::vector<Backend> capable_backends(const Target& target,
                                      OutputKind kind,
                                      bool optimize) {
  std::vector<Backend> answer;
  for (const Backend backend : K_FALLBACK_ORDER) {
    if (!is_available(backend, target) || !supports(backend, kind, target)) {
      continue;
    }
    if (optimize && !can_optimize(backend)) {
      continue;
    }
    answer.push_back(backend);
  }
  return answer;
}

Backend default_backend(const Target& target) {
  if (target.is_wasm() && is_available(Backend::DirectWasm, target)) {
    return Backend::DirectWasm;
  }
  if (is_available(Backend::Llvm, target)) {
    return Backend::Llvm;
  }
  if (is_available(Backend::DirectWasm, target)) {
    return Backend::DirectWasm;
  }
  return Backend::None;
}

Backend default_backend() {
  return default_backend(host_target());
}

bool backend_available(Backend backend) {
  return is_available(backend);
}

Backend preferred_backend(const Target& target, bool optimize) {
  if (!optimize) {
    for (const Backend backend :
         {Backend::DirectRiscv64, Backend::DirectX86_64}) {
      if (is_available(backend, target) &&
          supports(backend, OutputKind::Object, target)) {
        return backend;
      }
    }
  }
  return default_backend(target);
}

Backend select_backend(const Target& target, OutputKind kind, bool optimize) {
  const Backend preferred = preferred_backend(target, optimize);
  const auto usable = [&](const Backend backend) {
    return is_available(backend, target) && supports(backend, kind, target) &&
           (!optimize || can_optimize(backend));
  };
  if (usable(preferred)) {
    return preferred;
  }
  for (const Backend backend : capable_backends(target, kind, optimize)) {
    if (backend != preferred) {
      return backend;
    }
  }
  return preferred;
}

}  // namespace codegen
