// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <optional>
#include <span>
#include <string_view>

#include "diag/bag.h"
#include "diag/origin.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/mem/arena.h"
#include "source/source.h"

namespace pkg {

// Toolchain selection for the goal package. Optional file; absent
// means defaults everywhere.
constexpr std::string_view TOOLCHAIN_FILE_NAME = "toolchain.toml";

// How the goal package links: the system driver handed to the link
// step, and the arguments that driver is given. An empty driver
// selects the default toolchain driver. Views borrow arena storage
// owned by the caller of parse_toolchain().
struct Toolchain {
  std::string_view linker;
  std::span<const std::string_view> link_args;
  // Whether the goal package links without a C runtime: no startup
  // objects, no C library, and the compiler emits `_start` as the
  // entry instead of `main`.
  bool freestanding = false;
  std::optional<diag::Origin> linker_origin = std::nullopt;
  std::optional<diag::Origin> link_args_origin = std::nullopt;
  std::optional<diag::Origin> freestanding_origin = std::nullopt;
};

// Parses `.alcy/toolchain.toml` bytes. Unknown keys and mistyped known
// keys are both errors.
base::Result<Toolchain, diag::Reported> parse_toolchain(
    std::string_view bytes,
    std::string_view filename,
    source::FileId file,
    diag::DiagBag& bag,
    mem::Arena& arena);

}  // namespace pkg
