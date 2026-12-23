// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "target/target.h"

#include <span>
#include <string_view>

namespace target {

namespace {

constexpr Descriptor KNOWN_TARGET_TABLE[] = {
    {"x86_64-unknown-linux-gnu", "linux", "x86_64", "gnu", 64},
    {"i686-unknown-linux-gnu", "linux", "x86", "gnu", 32},
    {"aarch64-unknown-linux-gnu", "linux", "aarch64", "gnu", 64},
    {"armv7-unknown-linux-gnueabihf", "linux", "arm", "gnueabihf", 32},
    {"riscv64-unknown-linux-gnu", "linux", "riscv64", "gnu", 64},
    {"x86_64-unknown-linux-musl", "linux", "x86_64", "musl", 64},
    {"x86_64-apple-darwin", "darwin", "x86_64", "none", 64},
    {"aarch64-apple-darwin", "darwin", "aarch64", "none", 64},
    {"arm64-apple-darwin", "darwin", "aarch64", "none", 64},
    {"x86_64-pc-windows-msvc", "windows", "x86_64", "msvc", 64},
    {"i686-pc-windows-msvc", "windows", "x86", "msvc", 32},
    {"aarch64-pc-windows-msvc", "windows", "aarch64", "msvc", 64},
    {"wasm32-wasip1", "wasi", "wasm32", "p1", 32},
    {"wasm32-wasip2", "wasi", "wasm32", "p2", 32},
    {"wasm32-unknown-emscripten", "unknown", "wasm32", "none", 32},
};

constexpr std::string_view DEFAULT_CHECK_TABLE[] = {
    "x86_64-unknown-linux-gnu",  "i686-unknown-linux-gnu",
    "aarch64-unknown-linux-gnu", "armv7-unknown-linux-gnueabihf",
    "riscv64-unknown-linux-gnu", "x86_64-unknown-linux-musl",
    "x86_64-apple-darwin",       "aarch64-apple-darwin",
    "x86_64-pc-windows-msvc",    "i686-pc-windows-msvc",
    "aarch64-pc-windows-msvc",
};

}  // namespace

const std::span<const Descriptor> KNOWN_TARGETS = KNOWN_TARGET_TABLE;
const std::span<const std::string_view> DEFAULT_CHECK_TARGETS =
    DEFAULT_CHECK_TABLE;

const Descriptor* find(std::string_view triple) {
  for (const Descriptor& candidate : KNOWN_TARGET_TABLE) {
    if (candidate.triple == triple) {
      return &candidate;
    }
  }
  return nullptr;
}

}  // namespace target
