// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include "fpag/base/numeric.h"

namespace analyzer {

// The checks this component reports, counted from 1. The ids are its own:
// a component does not know how many components there are or what they
// are called, because `diag` turns (component, id) into the code a user
// reads. `C` is this component's letter; `diag/stage.h` has the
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
  DuplicateModule = 1,
  UnresolvedImport = 2,
  AmbiguousImport = 3,
  UnreachableFile = 4,
  InvalidPath = 5,
  InvalidModuleTree = 6,
  RecursiveType = 7,
  UnknownType = 8,
  DuplicateDefinition = 9,
  ReservedName = 10,
  ArityMismatch = 11,
  GenericArguments = 12,
  UnsupportedType = 13,
  InvalidIr = 14,
  TypeMismatch = 15,
  UnknownValue = 16,
  ArityError = 17,
  InvalidOperation = 18,
  NonExhaustiveMatch = 19,
  RefutableLet = 20,
  MustUse = 21,
  BadQuestion = 22,
  BadReturn = 23,
  BadAssignment = 24,
  BreakOutsideLoop = 25,
  NotCompKnown = 26,
  InvalidComp = 27,
  UnknownIntrinsic = 28,
  BadDropSignature = 29,
  DropOnCopy = 30,
  TooDeep = 31,
  ArenaExhausted = 32,
  // A `use` or a qualified path reached a module a dependency's
  // `[modules] export` list does not name, so the boundary keeps it
  // to the package that declares it.
  ExportWithheld = 33,
  // A capture list reached checking with an entry that cannot be
  // captured, or the body used an outer local the list does not
  // name, or declared one it never uses.
  InvalidCapture = 34,
  // The shared name table a checker and a lowerer intern into was
  // sized for fewer names than this package declares.
  NameTableExhausted = 35,
  // An operation that needs the opt-in, in safe code: a
  // call to an unsafe function or intrinsic, or a raw pointer
  // dereference, with no enclosing `unsafe { ... }` block.
  UnsafeOperation = 36,
  // An implementation of a spec its package seals to a project
  //  comes from outside that package and project.
  SpecSealed = 37,
  // A package's manifest seals a name that is not a spec the package
  // declares, so the seal would cover nothing.
  SpecSealUnknown = 38,
  // A declared super-spec does not name a spec in scope, or names one
  // with arguments, which supers do not support yet.
  SpecSuperBadTarget = 39,
  // A chain of super-specs returns to where it started.
  SpecSuperCycle = 40,
  // An implementation of a spec has no implementation of one of its
  // super-specs for the same target.
  SpecSuperMissing = 41,
  // A staged declaration of a compiler-owned operator spec does not
  // match the canonical shape the operator's meaning fixes.
  SpecCanonicalShape = 42,
  // A path head or a declaration is spelled the way a neighboring
  // language spells it, so the name is known but the shape is not
  SpellingSuggestion = 43,
  // A declaration or a struct field was reached from a module that
  // cannot see it: it is not `pub`, and the reach comes from outside
  // the module that declares it. A field follows the field's own
  // marker; an item or method follows the declaration's.
  PrivateAccess = 44,
  // A fixed-point placeholder leaves the `f` conversion implicit
  // (`{:.2}` for `{:.2f}`): the two are one piece, and the spelling
  // that says what it formats is what the lint asks for.
  FmtPrecisionImplicit = 45,
  // A generic item's name reached a dependent: the item is there, and
  // what a summary does not carry yet is its body.
  GenericItemUnavailable = 46,
  ImplOutsideItsHome = 47,
  UnmovableType = 48,
  // A repeat literal stores its element once per slot, so the element
  // has to be Copy: a move-only element would reach the array as many
  // owners of one value, and its destructor would end that value once
  // per slot.
  RepeatElementNotCopy = 49,
  // A size is an offset a pointer can carry: a shape whose size does
  // not fit has no layout to allocate, index, or step past.
  TypeTooLarge = 50,
  // A path names an associated function, so the member it reaches has to
  // be declared without a receiver: a method binds its receiver from the
  // value it is called on, and a path leaves that value out.
  MethodNeedsReceiver = 51,
  ConstInSpecImpl = 52,
  GenericAssociatedConst = 53,
  // An `asm` operand, clobber, or template malformed for the target:
  // an unknown register, a width the register cannot hold, a template
  // that is not straight-line, or a constraint that duplicates another.
  BadAsm = 54,
  // A `use` path names a type where only a module can stand: the
  // segments before the last open modules, and a type is no module.
  ImportRidesOnType = 55,
  // An import naming exactly what an earlier import already names: the
  // first binding stands and the repeat changes nothing. Two imports
  // under one name that resolve differently are AmbiguousImport, which
  // stays an error.
  DuplicateImport = 56,
  // A `#[mangle(never)]` generic function would write one symbol for
  // every instantiation.
  MangleOnGeneric = 57,
  // `main` is the synthesized entry's input, not a linker name of its
  // own; a never-mangled `main` would silently lose the attribute.
  MangleOnMain = 58,
};

}  // namespace analyzer
