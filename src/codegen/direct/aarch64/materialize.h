// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <vector>

#include "codegen/direct/aarch64/isa.h"
#include "codegen/direct/aarch64/minst.h"
#include "fpag/base/numeric.h"

namespace codegen::direct::aarch64 {

// Places a 64-bit constant in `dst`: one immediate instruction when the
// value rides one, else a movz/movk/movn sequence over its nonzero
// 16-bit chunks. The selector tries its own encodings first; this is
// the fallback both it and the allocator share.
void emit_materialize(std::vector<MInst>& insts, Reg dst, i64 value);
void emit_materialize(Body& body, Reg dst, i64 value);

// Whether `value` spells as an FMOV immediate (a normalized mantissa
// with four fraction bits and an exponent in [-3, 4]), and if so the
// imm8 encoding. The selector tries this before its literal pool.
[[nodiscard]] bool fmov_imm8_f32(f32 value, u8& encoding);
[[nodiscard]] bool fmov_imm8_f64(f64 value, u8& encoding);

}  // namespace codegen::direct::aarch64
