// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <string_view>

#include "diag/diagnostic.h"
#include "diag/stage.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"

namespace ir {

class Storage;

enum class VerificationErrorKind : u8 {
  FunctionBlocksOutOfRange,
  FunctionParamTypesOutOfRange,
  BlockInstrsOutOfRange,
  BlockParamsOutOfRange,
  BlockParamRegOutOfRange,
  InstrOperandsOutOfRange,
  InstrDstOutOfRange,
  UnknownOperandTag,
  OperandIdxOutOfRange,
  TypeIdxOutOfRange,
  StructFieldsOutOfRange,
  TypeMetadataOutOfRange,
  UndefinedRegister,
  RedefinedRegister,
  UnterminatedBlock,
  MisplacedTerminator,
  InvalidCallee,
  InvalidBranchTarget,
  InvalidCondBr,
  InvalidSwitch,
  InvalidGetElementPtr,
  InvalidExtractInsert,
  InvalidBorrow,
  InvalidMemcopy,
  InvalidMemset,
  InvalidTypeQuery,
  EnumFieldsOutOfRange,
  TupleFieldsOutOfRange,
  FuncFieldsOutOfRange,
  // A struct's or enum's generic argument range leaves the type table.
  StructParamsOutOfRange,
  EnumParamsOutOfRange,
  // A struct's field-layout hint range leaves the hint table.
  StructLayoutHintsOutOfRange,
  // A function's instantiation argument range leaves the type table.
  FunctionGenericsOutOfRange,
  // A symbol kind or calling convention the format does not define.
  InvalidSymbolKind,
  InvalidCallingConvention,
  // An opcode enumerator this compiler does not define: a reader casts a
  // byte, so `Instruction::op` can hold any value.
  UnknownOpcode,
  // An instruction whose operand count cannot belong to its opcode.
  InstrOperandArity,
  // A parametric callee row, its argument range, or a listed parametric
  // function leaves the table it names.
  ParametricCalleeOutOfRange,
  ParametricCalleeArgsOutOfRange,
  ParametricFunctionOutOfRange,
  // A parametric end in a body the specialization pass resolved: no
  // pass rewrites it, so it would reach a backend.
  MisplacedParametricDrop,
  // A callee record in a body the specialization pass resolved: the
  // call would reach a backend as an opcode operand it cannot name
  MisplacedParametricCall,
  // A type parameter in a body the specialization pass resolved: no
  // layout answers for it, and no pass replaces it.
  MisplacedParametricType,
  // An operand that names a register of another primitive type, or of
  // another value width: the register's row and the operand naming it are
  // two of the places a value's type is written, and a reader of the
  // artifact takes one of them as the width of the word. A pointer-shaped
  // type on either side names an address, which is a word wide whatever
  // the row holds.
  OperandTypeMismatch,
  // A semantic marker in a published body: no pass will resolve it before
  // a backend sees it. Appended last so existing diagnostic ids keep their
  // ordinals.
  MisplacedSemanticMarker,
  // A register row's definition index leaves the instruction table. The
  // overlay's shape questions dereference it without a second word of
  // metadata, so a reader of the artifact would reach past the table.
  RegisterDefOutOfRange,

  // An InlineAsm operand, descriptor, or clobber contract that the
  // verifier can check without a target. Appended last for the same
  // reason.
  InvalidInlineAsm,
};

struct VerificationError {
  VerificationErrorKind kind;
  // The idx value of the offending entity (function, block, instruction,
  // operand, or register, depending on kind).
  u32 index;

  // This error as a span-less diagnostic.
  diag::Diagnostic to_diagnostic() const;
};

std::string_view format_as(const VerificationErrorKind kind);

using VerificationResult = base::Result<void, VerificationError>;

// `ir` owns no enum of its own: the code is the kind's ordinal,
// shifted by one because ids start at 1, so a kind and its code cannot
// drift apart and adding a kind needs no renumbering. The message is the
// kind name. Human-friendly texts arrive with later phases that know
// source locations.
inline diag::Diagnostic VerificationError::to_diagnostic() const {
  const u8 id = static_cast<u8>(kind) + 1;
  return diag::Diagnostic{
      .severity = diag::Severity::Error,
      .code = diag::Code{diag::Stage::Ir, id},
      .check_name = {},
      .message = format_as(kind),
      .has_primary = false,
  };
}

// Checks structural invariants of the storage: index range bounds, operand
// tag validity, single-definition of registers, terminator placement, and
// callee/branch target shapes. Does not type-check instructions; that is
// the analyzer's job.
VerificationResult verify_storage(const Storage& storage);

}  // namespace ir
