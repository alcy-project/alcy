// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "codegen/target.h"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "config/build_config.h"
#include "ir/type.h"
#include "target/target.h"

namespace codegen {

bool Target::is_windows() const {
  return triple.find("windows") != std::string::npos;
}

bool Target::is_wasm() const {
  return triple.rfind("wasm", 0) == 0;
}

bool Target::is_linux() const {
  return triple.find("linux") != std::string::npos;
}

bool Target::is_apple() const {
  // The vendor spells the object format here: an apple triple is the
  // one Mach-O target the tree builds for, whatever the OS component
  // carries (darwin, macos, and the version suffixes they take).
  return triple.find("apple") != std::string::npos ||
         triple.find("darwin") != std::string::npos ||
         triple.find("macos") != std::string::npos;
}

std::string_view arch_of(std::string_view triple) {
  const usize dash = triple.find('-');
  return dash == std::string_view::npos ? triple : triple.substr(0, dash);
}

std::string host_triple() {
  // Spelled from the compiler's own platform macros rather than asked of
  // LLVM, because a build with no LLVM still answers this. The values are
  // what llvm::sys::getDefaultTargetTriple names the same hosts, minus
  // the OS version suffix a Darwin triple can carry: the LLVM backend
  // accepts a versionless triple and derives the same machine from it.
#if BUILD_FLAG(IS_OS_ASMJS)
  return "wasm32-unknown-emscripten";
#elif BUILD_FLAG(IS_OS_WIN)
#if BUILD_FLAG(IS_ARCH_ARM64)
  return "aarch64-pc-windows-msvc";
#else
  return "x86_64-pc-windows-msvc";
#endif
#elif BUILD_FLAG(IS_OS_MAC)
#if BUILD_FLAG(IS_ARCH_ARM64)
  return "arm64-apple-darwin";
#else
  return "x86_64-apple-darwin";
#endif
#elif BUILD_FLAG(IS_OS_LINUX)
#if BUILD_FLAG(IS_ARCH_X86_64)
  return "x86_64-unknown-linux-gnu";
#elif BUILD_FLAG(IS_ARCH_ARM64)
  return "aarch64-unknown-linux-gnu";
#elif BUILD_FLAG(IS_ARCH_RISCV64)
  return "riscv64-unknown-linux-gnu";
#else
#error "no host triple for this Linux architecture"
#endif
#else
#error "no host triple for this platform"
#endif
}

Target host_target() {
  Target target{host_triple(), ir::PointerWidth::W64};
#if BUILD_FLAG(IS_OS_ASMJS)
  // The one host this build runs on whose pointers are not 64-bit.
  target.width = ir::PointerWidth::W32;
#endif
  return target;
}

std::vector<std::string> target_names() {
  std::vector<std::string> names{"host"};
  for (const target::Descriptor& known : target::KNOWN_TARGETS) {
    names.emplace_back(known.triple);
  }
  return names;
}

std::optional<Target> target_from_name(std::string_view name) {
  if (name == "host") {
    return host_target();
  }
  const target::Descriptor* known = target::find(name);
  if (known == nullptr) {
    return std::nullopt;
  }
  Target target{std::string(name), known->width_bits == 32
                                       ? ir::PointerWidth::W32
                                       : ir::PointerWidth::W64};
  return target;
}

}  // namespace codegen
