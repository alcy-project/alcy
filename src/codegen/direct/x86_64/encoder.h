// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <string>
#include <vector>

#include "codegen/direct/x86_64/minst.h"
#include "fpag/base/numeric.h"

namespace codegen::direct::x86_64 {

// The relocation types this backend's patches carry, in the ELF
// numbering for the machine.
constexpr u32 R_X86_64_64 = 1;
constexpr u32 R_X86_64_PC32 = 2;
constexpr u32 R_X86_64_PLT32 = 4;

// One body's bytes, plus the patches the references in it ask for.
struct Encoded {
  std::vector<u8> bytes;
  // Byte offset of every label in `bytes`, indexed by label id.
  std::vector<u64> label_offsets;
  // Byte offset of every instruction in `bytes`, parallel to the
  // body's instructions.
  std::vector<u64> inst_offsets;
  struct Patch {
    // Where in `bytes` the four bytes the patch fills start.
    u64 offset = 0;
    u32 type = R_X86_64_PC32;
    // The name the patch reaches.
    std::string symbol;
    i64 addend = 0;
  };
  std::vector<Patch> patches;
};

// Encodes an allocated body. Every vreg must be gone; the encoder reads
// registers, immediates, memory, and the names of things it cannot see.
// Branches to labels inside the body are patched here, so a body's bytes
// are final and only its symbol references reach the object.
[[nodiscard]] Encoded encode(const Body& body);

}  // namespace codegen::direct::x86_64
