// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include "fpag/base/numeric.h"

namespace pipeline {

// The checks this component reports, counted from 1. The ids are its own:
// a component does not know how many components there are or what they
// are called, because `diag` turns (component, id) into the code a user
// reads. `I` is this component's letter; `diag/stage.h` has the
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
  NoManifest = 1,
  IoError = 2,
  NotImplemented = 3,
  NoTargets = 4,
  LinkError = 5,
  // Moved here with the parse stage: the syntax arena belongs to the run
  // rather than to one file, so the check went to whoever drives the
  // files through it.
  SpanArenaExhausted = 6,
  UnknownSourceFile = 7,
  InvalidSourcePath = 8,
  // `compile foo` with no `-o`: a mode whose suffix is empty has nothing
  // to name the artifact with, so the caller has to.
  NoOutputName = 9,
  // Moved here from `pkg` with the selection: which files a manifest
  // makes modules is a question about what discovery found, so it belongs
  // to the module that ran it.
  InvalidModuleSelection = 10,
  UnselectedFile = 11,
  // The triple names a backend this build of the compiler does not
  // contain, so there is no layout to emit against.
  UnknownTarget = 12,
  // A path dependency resolves into a directory already being
  // resolved, so the closure would never end.
  DependencyCycle = 13,
  // A dependency's manifest name is not one module path
  // segment, so it cannot name the package root a `use`
  // spells.
  DependencyBadName = 14,
  // Two package roots would open under one spelling: two
  // dependencies behind one identity, a dependency named like
  // the package that loads it, or one named like a staged
  // standard-library member.
  DependencyIdentityClash = 15,
  // A project specifier does not match the project manifest it
  // points at: the owner or name differs, or the member it
  // names is not one the project lists.
  DependencyProjectMismatch = 16,
  // The build's backend cannot write the requested kind of output: an
  // object-only backend asked for a module, or the reverse.
  UnsupportedOutput = 17,
  // A release build asked a backend that has no optimizer for optimized
  // code; the code would be silently unoptimized otherwise.
  NoOptimizer = 18,
  // The module writer failed. Objects have their own failure so the
  // message can name what was being written.
  CannotEmitModule = 19,
  // No backend was compiled in at all: the command can check, and a
  // build command says so here.
  NoBackend = 20,
  // The command line named a profile neither built in nor declared by
  // the goal package's .alcy/profile.toml.
  UnknownProfile = 21,
  // The pipeline's release passes rebuilt the IR and the verifier
  // refused it: a pass wrote something structurally invalid.
  OptimizeFailed = 22,
  // A named source is not a regular file: a pipe or a device reports
  // no size and cannot be mapped, so it would load as empty.
  SourceNotRegular = 23,
  // A binary target declares no free `main`: the program reaches the
  // linker, whose failure names the tool rather than the entry point.
  NoEntryPoint = 24,
  // A `#[test] fn` writes a return type. A run reports a test by whether it
  // returned, so a value has no reader; a helper beside the test is what
  // one that needs a value calls.
  TestReturns = 25,
  // A `#[test] fn` named `main`. The run writes the entry point its
  // module needs, so a test cannot declare one.
  TestNamedMain = 26,
  // A `#[test] fn` takes a name its module declares at its own level:
  // both are items of one namespace, so the module would hold two of
  // that name.
  TestCollidesWithItem = 27,
  // Two `#[test] fn`s take one name, which the module would likewise hold
  // twice.
  TestDuplicateName = 28,
  // `alcy test` was given a project manifest, which names the packages
  // that carry tests rather than carrying them itself.
  TestProjectGiven = 29,
  // The target is not a machine that starts a process, so a test process
  // cannot be the unit a run reports.
  TestTargetNotRunnable = 30,
  // The executable the run built could not be started. A test is reported
  // by the status its process exited with, and a process that never
  // existed has none.
  CannotStartProcess = 31,
  // A module the run enters through declares a name its generated
  // driver declares: both are items of one namespace, so the tree would
  // hold two of that name and resolution would point at the generated
  // module rather than the reader's.
  TestDriverReserved = 32,
  // wasmtime is not on PATH to start a wasm module.
  WasmInterpreterUnavailable = 35,
  // The package is being built for a target its manifest does not
  // declare in `targets`.
  UndeclaredTarget = 38,
  // A dependency does not declare the target the package is being
  // built or checked for, so what it does on that target is unknown.
  DependencyTargetNotDeclared = 39,
  // The path a command was given names nothing on the filesystem, so
  // there is no manifest question to ask yet.
  NoSuchDirectory = 40,
  // The path a command was given exists but is not a directory, so no
  // manifest can sit in it.
  NotADirectory = 41,
  // The manifest is there, but its bytes cannot be read: an open or
  // mapping failure, not an absence.
  CannotReadManifest = 42,
  // A file a command was pointed at names nothing on the filesystem.
  NoSuchFile = 43,
  // An `--x86-asm-syntax` spelling that is not the default rode a
  // target whose asm output has no x86 dialect to switch.
  AsmSyntaxNotApplicable = 44,
  // A `--feature` or a manifest feature the toolchain's table does not
  // spell.
  UnknownFeature = 45,
  // A profile named a backend that cannot serve this target and output
  // kind, so the build selected another backend and warned.
  BackendFallback = 46,
  // An explicitly requested debug-info level the chosen backend and
  // target cannot carry for the requested output; a level that only a
  // built-in default asked for is lowered with a note instead.
  DebugInfoUnsupported = 47,
};

}  // namespace pipeline
