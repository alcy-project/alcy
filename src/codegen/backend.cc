// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "codegen/backend.h"

#include <optional>
#include <string_view>

namespace codegen {

std::string_view backend_name(Backend backend) {
  switch (backend) {
    case Backend::None: return "none";
    case Backend::Llvm: return "llvm";
    case Backend::DirectWasm: return "direct-wasm";
    case Backend::DirectX86_64: return "direct-x86_64";
    case Backend::DirectRiscv64: return "direct-riscv64";
  }
  return "none";
}

std::optional<Backend> backend_from_name(std::string_view name) {
  if (name == "llvm") {
    return Backend::Llvm;
  }
  if (name == "direct-wasm") {
    return Backend::DirectWasm;
  }
  if (name == "direct-x86_64") {
    return Backend::DirectX86_64;
  }
  if (name == "direct-riscv64") {
    return Backend::DirectRiscv64;
  }
  return std::nullopt;
}

}  // namespace codegen
