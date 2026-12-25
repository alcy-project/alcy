// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <string_view>

#include "codegen/direct/runtime_registry.h"
#include "codegen/direct/x86_64/minst.h"
#include "codegen/direct/x86_64/rodata.h"

// The runtime one object carries: the bodies a program's own code
// calls through the runtime symbols, each written in the machine's own
// instructions at the C ABI the declaration spelled. The set is what a
// program can reach; a name outside it is a construct this backend has
// no answer for yet.
namespace codegen::direct::x86_64::runtime {

// Whether the runtime has a body for the external symbol `name`: a
// runtime symbol decodes to the item its kind spells, and a plain name
// matches only itself.
[[nodiscard]] bool defines(std::string_view name);

// The body for one symbol. `defines` answers first; a name it refuses
// is an emitter bug, not an input the reader can fix.
[[nodiscard]] Body build(std::string_view name,
                         RoData& rodata,
                         const RuntimeOptions& options = {});

}  // namespace codegen::direct::x86_64::runtime

