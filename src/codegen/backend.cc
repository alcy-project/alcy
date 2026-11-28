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
    case Backend::Direct: return "direct";
  }
  return "none";
}

std::optional<Backend> backend_from_name(std::string_view name) {
  if (name == "llvm") {
    return Backend::Llvm;
  }
  if (name == "direct") {
    return Backend::Direct;
  }
  return std::nullopt;
}

}  // namespace codegen
