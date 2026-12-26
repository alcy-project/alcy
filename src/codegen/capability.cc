// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "codegen/capability.h"

#include <array>
#include <optional>
#include <string_view>
#include <vector>

#include "codegen/backend.h"
#include "codegen/target.h"

namespace codegen {
namespace {

constexpr std::array<Backend, 2> FALLBACK_ORDER = {Backend::Llvm,
                                                   Backend::Direct};

bool has_llvm_pair(TargetArch arch) {
  switch (arch) {
    case TargetArch::Wasm32:
#if ALCY_CODEGEN_HAS_LLVM_WASM32
      return true;
#else
      return false;
#endif
    case TargetArch::X86_64:
    // The one X86 backend answers for both widths; the pair boolean
    // names the 64-bit spelling because that is the host it ships for.
    case TargetArch::X86_32:
#if ALCY_CODEGEN_HAS_LLVM_X86_64
      return true;
#else
      return false;
#endif
    case TargetArch::Arm:
#if ALCY_CODEGEN_HAS_LLVM_ARM
      return true;
#else
      return false;
#endif
    case TargetArch::Riscv64:
#if ALCY_CODEGEN_HAS_LLVM_RISCV64
      return true;
#else
      return false;
#endif
    case TargetArch::Aarch64:
#if ALCY_CODEGEN_HAS_LLVM_AARCH64
      return true;
#else
      return false;
#endif
    case TargetArch::Unknown:
      // Resolving an unknown triple happens at emission, where the
      // target machine names the machine it does not know.
      return true;
  }
  return false;
}

bool has_direct_pair(TargetArch arch) {
  switch (arch) {
    case TargetArch::Wasm32:
#if ALCY_CODEGEN_HAS_DIRECT_WASM32
      return true;
#else
      return false;
#endif
    case TargetArch::X86_64:
#if ALCY_CODEGEN_HAS_DIRECT_X86_64
      return true;
#else
      return false;
#endif
    case TargetArch::X86_32:
    case TargetArch::Arm: return false;
    case TargetArch::Riscv64:
#if ALCY_CODEGEN_HAS_DIRECT_RISCV64
      return true;
#else
      return false;
#endif
    case TargetArch::Aarch64:
#if ALCY_CODEGEN_HAS_DIRECT_AARCH64
      return true;
#else
      return false;
#endif
    case TargetArch::Unknown: return false;
  }
  return false;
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
  if (triple.starts_with("i386") || triple.starts_with("i586") ||
      triple.starts_with("i686")) {
    return TargetArch::X86_32;
  }
  if (triple.starts_with("riscv64")) {
    return TargetArch::Riscv64;
  }
  if (triple.starts_with("aarch64") || triple.starts_with("arm64")) {
    return TargetArch::Aarch64;
  }
  // After arm64: the 32-bit ARM spellings (armv7, arm, thumbv7) share
  // the prefix the 64-bit one is checked by above.
  if (triple.starts_with("arm") || triple.starts_with("thumb")) {
    return TargetArch::Arm;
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
    case Backend::Direct:
      return has_direct_pair(TargetArch::Wasm32) ||
             has_direct_pair(TargetArch::X86_64) ||
             has_direct_pair(TargetArch::Riscv64) ||
             has_direct_pair(TargetArch::Aarch64);
  }
  return false;
}

bool is_available(Backend backend, const Target& target) {
  if (!is_available(backend)) {
    return false;
  }
  switch (backend) {
    case Backend::None: return false;
    // LLVM answers for the architectures this binary linked; an
    // unknown triple is left to emission, where resolving the target
    // machine names the machine rather than the backend.
    case Backend::Llvm: return has_llvm_pair(target_arch(target));
    case Backend::Direct: return has_direct_pair(target_arch(target));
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
    case Backend::Direct:
      switch (target_arch(target)) {
        case TargetArch::Wasm32:
          return kind == OutputKind::Module && target.is_wasm();
        case TargetArch::X86_64:
        case TargetArch::Riscv64:
        case TargetArch::Aarch64:
          return (kind == OutputKind::Object || kind == OutputKind::Assembly) &&
                 target.is_linux();
        case TargetArch::X86_32:
        case TargetArch::Arm:
        case TargetArch::Unknown: return false;
      }
      return false;
  }
  return false;
}

bool can_optimize(Backend backend) {
  switch (backend) {
    case Backend::None: return false;
    case Backend::Llvm: return is_available(Backend::Llvm);
    case Backend::Direct:
      // The direct emitters have no middle end of their own; the
      // pipeline's IR passes are the optimizer, and they run before any
      // backend is chosen.
      return true;
  }
  return false;
}

namespace {

bool is_usable(Backend backend,
               const Target& target,
               OutputKind kind,
               bool optimize) {
  return is_available(backend, target) && supports(backend, kind, target) &&
         (!optimize || can_optimize(backend));
}

}  // namespace

std::vector<Backend> capable_backends(const Target& target,
                                      OutputKind kind,
                                      bool optimize) {
  std::vector<Backend> answer;
  for (const Backend backend : FALLBACK_ORDER) {
    if (!is_usable(backend, target, kind, optimize)) {
      continue;
    }
    answer.push_back(backend);
  }
  return answer;
}

CapabilityAdvice suggestions(UnsupportedReason reason,
                             const Target& target,
                             OutputKind kind,
                             bool optimize) {
  CapabilityAdvice answer;
  if (reason == UnsupportedReason::UnknownName) {
    answer.candidates = capable_backends(target, kind, optimize);
    return answer;
  }
  const TargetArch arch = target_arch(target);
  const bool compiled_arch = is_available(Backend::Direct, target);
  const bool elf_arch = arch == TargetArch::X86_64 ||
                        arch == TargetArch::Riscv64 ||
                        arch == TargetArch::Aarch64;
  answer.os_mismatch = compiled_arch && elf_arch && !target.is_linux() &&
                       !supports(Backend::Direct, kind, target);
  answer.candidates = capable_backends(target, kind, optimize);
  return answer;
}

Backend default_backend(const Target& target) {
  if (target.is_wasm() && is_available(Backend::Direct, target)) {
    return Backend::Direct;
  }
  if (is_available(Backend::Llvm, target)) {
    return Backend::Llvm;
  }
  if (is_available(Backend::Direct, target)) {
    return Backend::Direct;
  }
  return Backend::None;
}

Backend default_backend() {
  return default_backend(host_target());
}

namespace {

Backend preferred_backend(const Target& target, bool optimize) {
  if (!optimize && is_available(Backend::Direct, target) &&
      supports(Backend::Direct, OutputKind::Object, target)) {
    return Backend::Direct;
  }
  return default_backend(target);
}

}  // namespace

Backend select_backend(const Target& target, OutputKind kind, bool optimize) {
  const Backend preferred = preferred_backend(target, optimize);
  if (is_usable(preferred, target, kind, optimize)) {
    return preferred;
  }
  for (const Backend backend : capable_backends(target, kind, optimize)) {
    if (backend != preferred) {
      return backend;
    }
  }
  return preferred;
}

bool selection_fell_back(const Target& target, OutputKind kind, bool optimize) {
  return select_backend(target, kind, optimize) !=
         preferred_backend(target, optimize);
}

}  // namespace codegen
