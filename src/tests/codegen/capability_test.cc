// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "codegen/capability.h"

#include <vector>

#include "codegen/backend.h"
#include "codegen/target.h"
#include "doctest/doctest.h"
#include "ir/type.h"

namespace codegen {

TEST_CASE("Target architecture is read from the triple") {
  CHECK(target_arch(Target{"x86_64-unknown-linux-gnu",
                           ir::PointerWidth::W64}) == TargetArch::X86_64);
  CHECK(target_arch(Target{"riscv64-unknown-linux-gnu",
                           ir::PointerWidth::W64}) == TargetArch::Riscv64);
  CHECK(target_arch(Target{"wasm32-unknown-emscripten",
                           ir::PointerWidth::W32}) == TargetArch::Wasm32);
  CHECK(target_arch(Target{"aarch64-apple-darwin", ir::PointerWidth::W64}) ==
        TargetArch::Aarch64);
  CHECK(target_arch(Target{"i686-unknown-linux-gnu", ir::PointerWidth::W32}) ==
        TargetArch::X86_32);
  CHECK(target_arch(Target{"armv7-unknown-linux-gnueabihf",
                           ir::PointerWidth::W32}) == TargetArch::Arm);
  CHECK(target_arch(Target{"unknown-unknown-unknown", ir::PointerWidth::W64}) ==
        TargetArch::Unknown);
}

TEST_CASE("Direct capability is keyed by architecture and operating system") {
  const Target x86{"x86_64-unknown-linux-gnu", ir::PointerWidth::W64};
  const Target windows{"x86_64-pc-windows-msvc", ir::PointerWidth::W64};
  const Target mac{"x86_64-apple-darwin", ir::PointerWidth::W64};
  const Target riscv{"riscv64-unknown-linux-gnu", ir::PointerWidth::W64};
  const Target aarch64{"aarch64-unknown-linux-gnu", ir::PointerWidth::W64};
  const Target wasm{"wasm32-unknown-emscripten", ir::PointerWidth::W32};

  // The emitter is compiled on every host, but its object format is ELF:
  // availability follows the architecture, capability adds the OS rule.
  CHECK(is_available(Backend::Direct, windows));
  CHECK(is_available(Backend::Direct, mac));
  CHECK(is_available(Backend::Direct, x86));
  CHECK(is_available(Backend::Direct, riscv));
  CHECK(!supports(Backend::Direct, OutputKind::Object, windows));
  CHECK(!supports(Backend::Direct, OutputKind::Object, mac));
  CHECK(supports(Backend::Direct, OutputKind::Object, x86));
  CHECK(supports(Backend::Direct, OutputKind::Assembly, riscv));
  CHECK(is_available(Backend::Direct, aarch64));
  CHECK(supports(Backend::Direct, OutputKind::Object, aarch64));
  CHECK(supports(Backend::Direct, OutputKind::Assembly, aarch64));
  CHECK(!supports(Backend::Direct, OutputKind::Object,
                  Target{"aarch64-apple-darwin", ir::PointerWidth::W64}));
  CHECK(supports(Backend::Direct, OutputKind::Module, wasm));
  CHECK(!supports(Backend::Direct, OutputKind::Assembly, wasm));
  CHECK(!supports(Backend::Direct, OutputKind::Module, x86));
}

TEST_CASE("Capability lists carry availability and the optimizer question") {
  const Target x86{"x86_64-unknown-linux-gnu", ir::PointerWidth::W64};
  const std::vector<Backend> debug = capable_backends(x86, OutputKind::Object);
  CHECK(!debug.empty());
#if ALCY_BACKEND_LLVM
  CHECK(debug.front() == Backend::Llvm);
#else
  CHECK(debug.front() == Backend::Direct);
#endif

  const std::vector<Backend> optimized =
      capable_backends(x86, OutputKind::Object, /*optimize=*/true);
  CHECK(!optimized.empty());
  for (const Backend backend : optimized) {
    CHECK(can_optimize(backend));
  }

  const std::vector<Backend> modules =
      capable_backends(x86, OutputKind::Module);
  CHECK(modules.empty());
}

TEST_CASE("Selection falls back through the same table") {
  const Target windows{"x86_64-pc-windows-msvc", ir::PointerWidth::W64};
  const Backend chosen = select_backend(windows, OutputKind::Object, false);
  // No direct emitter writes a Windows object. LLVM wins when present;
  // without it the target's default is still named so the refusal has a
  // concrete backend to report.
#if ALCY_BACKEND_LLVM
  CHECK(chosen == Backend::Llvm);
#else
  CHECK(chosen == Backend::Direct);
#endif
}

TEST_CASE("Unoptimized aarch64 Linux selects the direct emitter") {
  const Target aarch64{"aarch64-unknown-linux-gnu", ir::PointerWidth::W64};
#if ALCY_CODEGEN_HAS_DIRECT_AARCH64
  CHECK(select_backend(aarch64, OutputKind::Object, false) == Backend::Direct);
  CHECK(select_backend(aarch64, OutputKind::Assembly, false) ==
        Backend::Direct);
#if ALCY_BACKEND_LLVM
  // No optimizer lives behind the direct emitter, so a release
  // request reaches LLVM.
  CHECK(select_backend(aarch64, OutputKind::Object, true) == Backend::Llvm);
#endif
#endif
}

TEST_CASE("Suggestions distinguish an OS mismatch from a missing emitter") {
  const Target windows{"x86_64-pc-windows-msvc", ir::PointerWidth::W64};
  const Target mac{"x86_64-apple-darwin", ir::PointerWidth::W64};
  for (const Target& target : {windows, mac}) {
    const CapabilityAdvice advice =
        suggestions(UnsupportedReason::Incapable, target, OutputKind::Object);
    CHECK(advice.os_mismatch);
#if ALCY_BACKEND_LLVM
    CHECK(!advice.candidates.empty());
    CHECK(advice.candidates.front() == Backend::Llvm);
#else
    CHECK(advice.candidates.empty());
#endif
  }

  // A Linux machine no emitter answers: the OS is fine, so only the
  // missing-emitter half of the advice applies.
  const Target powerpc{"powerpc64le-unknown-linux-gnu", ir::PointerWidth::W64};
  const CapabilityAdvice other =
      suggestions(UnsupportedReason::Incapable, powerpc, OutputKind::Object);
  CHECK(!other.os_mismatch);
#if ALCY_BACKEND_LLVM
  CHECK(!other.candidates.empty());
#else
  CHECK(other.candidates.empty());
#endif
}

TEST_CASE("Arm32 and x86_32 targets answer through the LLVM pair only") {
  const Target arm{"armv7-unknown-linux-gnueabihf", ir::PointerWidth::W32};
  const Target x86_32{"i686-pc-windows-msvc", ir::PointerWidth::W32};
  // No direct emitter is compiled for either architecture, so
  // availability is the LLVM pair's alone and selection lands there.
  CHECK(!is_available(Backend::Direct, arm));
  CHECK(!is_available(Backend::Direct, x86_32));
#if ALCY_CODEGEN_HAS_LLVM_ARM
  CHECK(is_available(Backend::Llvm, arm));
  CHECK(select_backend(arm, OutputKind::Object, false) == Backend::Llvm);
#else
  CHECK(!is_available(Backend::Llvm, arm));
#endif
#if ALCY_CODEGEN_HAS_LLVM_X86_64
  CHECK(is_available(Backend::Llvm, x86_32));
  CHECK(select_backend(x86_32, OutputKind::Object, false) == Backend::Llvm);
#endif
}

TEST_CASE("Unoptimized suggestions respect the optimizer question") {
  const Target x86{"x86_64-unknown-linux-gnu", ir::PointerWidth::W64};
  const CapabilityAdvice debug =
      suggestions(UnsupportedReason::Incapable, x86, OutputKind::Object);
  const CapabilityAdvice release =
      suggestions(UnsupportedReason::Incapable, x86, OutputKind::Object,
                  /*optimize=*/true);
  CHECK(!debug.candidates.empty());
  CHECK(!release.candidates.empty());
  for (const Backend backend : release.candidates) {
    CHECK(can_optimize(backend));
  }
}

}  // namespace codegen
