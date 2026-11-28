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
  CHECK(target_arch(Target{"unknown-unknown-unknown", ir::PointerWidth::W64}) ==
        TargetArch::Unknown);
}

TEST_CASE("Direct capability is keyed by architecture and operating system") {
  const Target x86{"x86_64-unknown-linux-gnu", ir::PointerWidth::W64};
  const Target windows{"x86_64-pc-windows-msvc", ir::PointerWidth::W64};
  const Target mac{"x86_64-apple-darwin", ir::PointerWidth::W64};
  const Target riscv{"riscv64-unknown-linux-gnu", ir::PointerWidth::W64};
  const Target wasm{"wasm32-unknown-emscripten", ir::PointerWidth::W32};

  // The emitter is compiled on every host, but its object format is ELF:
  // availability follows the architecture, capability adds the OS rule.
  CHECK(is_available(Backend::DirectX86_64, windows));
  CHECK(is_available(Backend::DirectX86_64, mac));
  CHECK(is_available(Backend::DirectX86_64, x86));
  CHECK(is_available(Backend::DirectRiscv64, riscv));
  CHECK(!supports(Backend::DirectX86_64, OutputKind::Object, windows));
  CHECK(!supports(Backend::DirectX86_64, OutputKind::Object, mac));
  CHECK(!supports(Backend::DirectRiscv64, OutputKind::Object, x86));
  CHECK(supports(Backend::DirectX86_64, OutputKind::Object, x86));
  CHECK(supports(Backend::DirectRiscv64, OutputKind::Assembly, riscv));
  CHECK(supports(Backend::DirectWasm, OutputKind::Module, wasm));
  CHECK(!supports(Backend::DirectWasm, OutputKind::Assembly, wasm));
  CHECK(!supports(Backend::DirectWasm, OutputKind::Module, x86));
}

TEST_CASE("Capability lists carry availability and the optimizer question") {
  const Target x86{"x86_64-unknown-linux-gnu", ir::PointerWidth::W64};
  const std::vector<Backend> debug = capable_backends(x86, OutputKind::Object);
  CHECK(!debug.empty());
  const bool is_native_debug =
      debug.front() == Backend::DirectX86_64 || debug.front() == Backend::Llvm;
  CHECK(is_native_debug);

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
  // No direct emitter writes a Windows object; the target's default is
  // still the backend a refusal names when LLVM is absent.
#if ALCY_BACKEND_LLVM
  CHECK(chosen == Backend::Llvm);
#else
  CHECK(chosen == Backend::None);
#endif
}

}  // namespace codegen
