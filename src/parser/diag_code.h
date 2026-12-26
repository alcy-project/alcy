// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include "fpag/base/numeric.h"

namespace parser {

// The checks this component reports, counted from 1. The ids are its own:
// a component does not know how many components there are or what they
// are called, because `diag` turns (component, id) into the code a user
// reads. `B` is this component's letter; `diag/stage.h` has the
// rest and `src/docs/diagnostics.md` says what each check means.
//
// Every id is spelled out rather than left to count from the one above.
// A reader then sees a check's code without counting lines, and
// inserting a check in the middle shows up as a diff to every id after
// it instead of shifting them silently.
//
// Ids start at 1: a zero id is never a check that exists, which is the
// ambiguity an optional code would otherwise have to answer for. 255 is
// the ceiling, which is what the `u8` gives; a component near it wants
// its checks split, not a wider field.
enum class DiagCode : u8 {
  UnexpectedToken = 1,
  ReservedWord = 2,
  InvalidTokenStream = 3,
  InvalidAst = 4,
  TooDeep = 5,
  RangeEndUnspelled = 6,
  OrPatternMismatch = 7,
  AlreadyBound = 8,
  // A declaration, a return, or another construct is spelled the way a
  // neighboring language spells it; the shape is recognized and the
  // message names the Alcy spelling.
  Spelling = 9,
  UnknownAttribute = 10,
  WhenUnknownTarget = 11,
  WhenUnknownValue = 12,
  WhenNotBoolean = 13,
  WhenUnexpectedToken = 14,
  WhenMalformed = 15,
  ReprNotOnStruct = 16,
  ReprUnknown = 17,
  ReprMalformed = 18,
  ReprEmpty = 19,
  WhenTargetIsBoolean = 20,
  WhenTargetIsString = 21,
  // A `#[test]` marker takes no argument and closes on its own; its
  // spelling is separate from the `when` gate's.
  TestMalformed = 22,
  // `#[inline(...)]` takes exactly one of always, hint, or never.
  InlineMalformed = 23,
  InlineUnknown = 24,
  InlineNotOnFunction = 25,
  WhenTargetIsInteger = 26,
  // `#[allow(...)]` takes rule-id strings and one `reason = "..."`.
  AllowMalformed = 27,
  AllowReasonRequired = 28,
  // `#[mangle(...)]` takes exactly one setting, `never` today.
  MangleMalformed = 29,
  MangleUnknown = 30,
  MangleNotApplicable = 31,
};

}  // namespace parser
