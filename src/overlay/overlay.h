// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <span>
#include <vector>

#include "fpag/base/numeric.h"
#include "fpag/str/string_pool_id.h"
#include "ir/common.h"
#include "ir/opcode.h"
#include "ir/storage.h"

namespace overlay {

// What a checked operation aborts on.
enum class Check : u8 {
  // The instruction is not checked.
  None,
  // `+`, `-`, `*`: the result does not fit the type.
  Overflow,
  // A shift count at or past the type's width.
  ShiftRange,
  // A signed `MIN / -1`.
  MinOverOne,
  // A read or write through a raw pointer: the pointer is null, or
  // the address is not aligned to the pointee. `--sanitize=undefined`
  // asks for these; they trap, they do not reach the panic runtime.
  RawDeref,
  // A tag read from a plain enum whose value names no variant:
  // memory was written as an enum that does not spell one.
  EnumTag,
};

// One instruction's check for this build. The definitions of the
// checks stay in the IR; an entry only names the diagnostic a checked
// build adds.
struct Entry {
  Check kind = Check::None;
  // The operand a condition reads when the instruction's own operands
  // are not the values the source wrote: a masked shift's raw count, or
  // a signed division's raw divisor. Invalid when they answer.
  ir::OperandIdx operand = ir::OperandIdx::invalid();
  // The rendered `file:line:column` the abort names, interned in the
  // build's string table. Empty when no site was rendered.
  str::StringPoolId site = str::EMPTY_STRING_ID;
};

// The build's checks, parallel to the storage's instructions. The IR is
// borrowed, never copied or rewritten; a backend reads an entry in
// place of the profile.
struct Overlay {
  std::vector<Entry> entries;
};

// Computes the overlay one build wants. With the checks off every entry
// stays `Check::None` and `sites` is not read; with them on, `sites`
// supplies the rendered spelling per instruction, parallel to the
// storage (an instruction past the span keeps the empty site). The
// undefined checks ride the sanitizer's request: raw-pointer reads and
// writes gain a trap-guarded entry whatever the overflow gate says.
Overlay build(const ir::Storage& storage,
              bool overflow_checks,
              bool undefined_checks,
              std::span<const str::StringPoolId> sites);

// What a checked build's aborts take from the IR, parallel to the
// storage's instructions. Neither range depends on the profile, so the
// same release passes run in every build.
struct Checks {
  // The check a checked build adds at the instruction, for the IR as
  // written: `Check::None` where the abort is ruled out. Folding the
  // operation deletes the abort, so a pass may only do it where its own
  // arithmetic settles that the check stays silent.
  std::vector<Check> kinds;
  // Instructions whose written form a check reads: the mask a shift
  // count is measured through, the select that keeps a signed division
  // off `MIN / -1`. Folding or pruning one leaves the check reading a
  // value the program never computed.
  std::vector<bool> raw;

  // Whether the passes must leave the instruction in place.
  bool keeps(usize at) const { return kinds[at] != Check::None || raw[at]; }
};

// Computes both ranges over the storage's instructions.
Checks checked_instructions(const ir::Storage& storage);

// The number of variants in the enum a place operand names, for the
// post-load tag check.
[[nodiscard]] u32 enum_variant_count(const ir::StorageState& state,
                                     const ir::Operand& place);

// Whether an overflow check fires on these operand values. A pass folds a
// checked `+`, `-` or `*` only where this answers no, and answers no for
// every other operation.
bool overflows(ir::Opcode op, ir::TypeTag tag, u64 left, u64 right);

}  // namespace overlay
