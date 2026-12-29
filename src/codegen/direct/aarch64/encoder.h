// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <string>
#include <vector>

#include "codegen/direct/aarch64/minst.h"
#include "fpag/base/numeric.h"

namespace codegen::direct::aarch64 {

// The relocation types this backend's patches carry, in the ELF
// numbering for the machine. An address takes the Adrp/Add pair; a
// call and a tail jump take their branch26 forms. The numbers are the
// AAELF64 assignments: JUMP26 is 282, CALL26 is 283.
constexpr u32 R_AARCH64_ABS64 = 257;
constexpr u32 R_AARCH64_ADR_PREL_PG_HI21 = 275;
constexpr u32 R_AARCH64_ADD_ABS_LO12_NC = 277;
constexpr u32 R_AARCH64_JUMP26 = 282;
constexpr u32 R_AARCH64_CALL26 = 283;

// How a label patch's displacement reaches its word, which the second
// pass reads to re-embed the right field. Symbol patches carry a
// relocation type instead and leave the word zero for the linker.
enum class PatchForm : u8 { Branch26, Cond19, Cb19, Adr, Adrp };

// One body's bytes and the label offsets they carry. Label operands
// are patched to their offsets in this pass.
struct Encoded {
  std::vector<u8> bytes;
  std::vector<u64> label_offsets;
  // Byte offset of every instruction, parallel to the body's.
  std::vector<u64> inst_offsets;
  struct Patch {
    u64 offset = 0;
    // Label patches are resolved locally; symbol patches survive as ELF
    // relocations for names another object carries.
    u32 label = 0;
    std::string symbol;
    u32 type = 0;
    PatchForm form = PatchForm::Branch26;
  };
  std::vector<Patch> patches;
};

[[nodiscard]] Encoded encode(const Body& body);

}  // namespace codegen::direct::aarch64
