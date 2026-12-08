// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <span>
#include <string_view>

#include "fpag/base/numeric.h"

namespace target {

// One target the toolchain knows how to talk about: enough of the
// triple to answer every question the frontend has to ask of it. The
// table is the single list both the parser (which evaluates `#[when]`
// against it) and the manifest check (which rejects unknown triples)
// read.
struct Descriptor {
  std::string_view triple;
  std::string_view os;
  std::string_view arch;
  std::string_view env;
  u32 width_bits;
};

// Every triple the toolchain knows, sorted by preference of use as the
// default check set. The last three are the WebAssembly targets; they
// are known for `--target` and `targets` in a manifest but are not part
// of the default `check --all-targets` set.
extern const std::span<const Descriptor> KNOWN_TARGETS;
// The triples `check --all-targets` uses when the package declares no
// `targets`: every non-WebAssembly entry of the table.
extern const std::span<const std::string_view> DEFAULT_CHECK_TARGETS;

const Descriptor* find(std::string_view triple);

}  // namespace target
