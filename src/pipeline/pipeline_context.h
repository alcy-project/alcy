// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "analyzer/resolve.h"
#include "ast/ast.h"
#include "base/hash.h"
#include "codegen/backend.h"
#include "codegen/capability.h"
#include "codegen/target.h"
#include "diag/bag.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/debug/profiler/profiler.h"
#include "fpag/mem/arena.h"
#include "i18n/language.h"
#include "ir/symbol_table.h"
#include "parser/attribute.h"
#include "pipeline/cache.h"
#include "pipeline/parsed_file.h"
#include "source/source.h"

namespace pipeline {

// The dependencies one run has staged (dependencies.h). The table is
// incomplete here so this header stays free of the loader's types;
// `staged_dependencies` makes one on first use.
struct StagedDependencies;

struct PipelineContext {
  // The dependencies the run has staged, keyed by directory: a project
  // build resolves each member's dependencies and the members share
  // theirs, so a directory is read once per run.
  std::unique_ptr<StagedDependencies> dependencies;
  StagedDependencies& staged_dependencies();

  mem::Arena arena;
  ast::AstArena ast;
  // The parser lanes the syntax arena was cut into, zero before the
  // first parse. A run that parses twice -- a project's members, one
  // after another -- keeps the first cut: the arena cannot be recut
  // once it has handed out a node, so a later parse uses at most this
  // many parsers.
  u32 parse_lanes = 0;
  source::SourceManager sources;
  // The files this run has already parsed, kept so a second call (the
  // next member of a project, say) does not parse them again. Nodes live
  // in `ast`, which outlives every caller, so an entry stays valid for
  // the rest of the run. Keyed by FileId; source files are added once.
  ParsedFiles parsed_cache;
  diag::DiagBag bag;
  // Long-lived string pool for lowering and codegen (function names,
  // string literals). Must outlive every phase that reads its ids.
  ir::SymbolTable strings;
  // The machine this run builds for: the host's triple and a 64-bit
  // pointer. One value, so the width the analyzer and lowering were
  // handed and the triple the backend writes cannot disagree, and so a
  // `--target` flag has one place to change.
  codegen::Target target = codegen::host_target();
  // Which backend writes the machine code this run produces. `--backend`
  // named it when `backend_named` stands; otherwise selection chose it,
  // and `backend_fallback` says whether that choice stepped past the
  // target's preferred backend. The refusal diagnostics read the pair
  // to report the selection honestly: an explicit name is the user's,
  // a default is the configuration's, a fallback is the table's.
  bool backend_named = false;
  bool backend_fallback = false;
  // Which backend writes the machine code this run produces. `--backend`
  // named it when `backend_named` stands; otherwise selection chose it,
  // and `backend_fallback` says whether that choice stepped past the
  // target's preferred backend. The refusal diagnostics read the pair
  // to report the selection honestly: an explicit name is the user's,
  // a default is the configuration's, a fallback is the table's.
  codegen::Backend backend = codegen::default_backend();
  // Standard library sources, populated by std_prelude and kept alive
  // for the command: the names borrow the generated tables and the bytes
  // live in the source manager under those names. Restaged when a later
  // call selects different members.
  bool std_staged = false;
  std::vector<std::string_view> std_selected;
  std::vector<analyzer::ModuleInput> std_inputs;
  // Profiler the phase scopes record into; null records nothing. The cli
  // points it at Profiler::global() when --timings or --time-trace is given; a
  // host embedding the pipeline points it at its own instance.
  debug::Profiler* profiler = nullptr;
  // How many threads a stage may spread over. Zero means the caller did not
  // ask, which reads as half the machine rather than as one thread: one is
  // what `-j 1` asks for.
  u32 jobs = 0;
  // An extra `.alcy/` directory named with `--config-dir`: the files it
  // holds answer before the goal package's own and any enclosing
  // directory's. Empty when the command line named none.
  std::string config_dir;
  // The file the goal package's manifest is read from, named with
  // `--manifest`. The package root does not move: paths inside the
  // manifest resolve against the root, and `.alcy/` is looked up beside
  // it. Empty reads the root's own alcy.toml.
  std::string manifest;
  // The CPU features the command line names, in the order given: a
  // `-` prefix removes one the manifest declared, the rest add.
  std::vector<std::string> feature_list;
  // The namespace heads the command line renames, as `spec=name`
  // pairs spelled `--alias "spec=name"`. A root dependency whose
  // specifier matches binds under the name.
  std::vector<std::string> alias_list;
  // The CPU features the build declares, resolved once per run: the
  // manifest's [target] features with the command line's --feature
  // applied. `target.has(...)` gates read this set.
  std::vector<std::string> features;
  // The compiler build's version string, for outputs that record it (the
  // IR binary's header). Empty when the host does not provide one.
  std::string_view version;
  // Whether this run builds a freestanding program: the backend emits
  // `_start` instead of `main`, and the link skips the C runtime
  //. Set from the goal package's toolchain file.
  bool freestanding = false;
  // The spelling an --emit=asm output uses; set from the CLI.
  codegen::AsmSyntax asm_syntax = codegen::AsmSyntax::Att;
  // The host SDK or import library the embedded linker chose, when the
  // link used it. Reported by --json as the one host input a native
  // executable build depends on; empty for every other artifact.
  std::string link_sdk_path;
  // Whether this run builds tests: `alcy test` sets it before parsing, so
  // a `#[when(testing)]` gate keeps its items and every other command
  // drops them. Invocation mode, not a property of the target.
  bool testing = false;
  // The resolved profile this run parses under, in the gate's
  // spellings: a `#[when(profile.*)]` gate reads these, so the
  // command sets them from the profile it resolved before parsing.
  // The defaults are the debug built-in's values.
  parser::ProfileFacts profile_facts;
  // Skip the build cache for this invocation (`--no-cache`): no lookup
  // and no store, so the pipeline can be measured and debugged without
  // it.
  bool no_cache = false;
  // What the emitted module is called: the package name a package,
  // project member, or run builds, the file stem a single-file build.
  // The backend names its module (and, derived from it, the split
  // parts a thin link reads) with it; empty falls back to the
  // backend's own default.
  std::string module_name;
  // `--allow-unsupported-targets`: report a dependency (or this package)
  // declaring targets the build does not name as a warning instead of an
  // error, and proceed anyway.
  bool allow_unsupported_targets = false;
  // What the cache did for this run, combined across targets with a
  // miss dominating. The command reports it.
  CacheOutcome cache_outcome = CacheOutcome::Off;
  // Digests of the dependency summaries this run resolved against. A
  // summary steers lowering the way a source does, so the cache key
  // carries them.
  std::vector<base::Digest128> summary_digests;
  // The files the run read to plan the build rather than to lower it: the
  // profile table and the toolchain. Nothing in them reaches the lowered
  // form, so the cache key leaves their bytes out.
  std::vector<source::FileId> plan_files;

  // `span_capacity` is the syntax arena's reservation. A case that has
  // to spend it can ask for less, the way `ast::AstArena` allows.
  // `name_capacity` caps the name table's distinct names; zero takes its
  // default, and a case that has to spend it asks for less the same way.
  ~PipelineContext();
  explicit PipelineContext(
      i18n::Language language,
      usize span_capacity = ast::AstArena::DEFAULT_SPAN_CAPACITY,
      usize name_capacity = 0);

  // The thread count `parse_files` reads with, which is one unless the
  // command line asked for more. Reading files is the only work spread
  // over threads, so nothing after it is bounded by this.
  // How many threads the command asked for: `-j`'s count, or half the
  // machine when it said nothing, and never fewer than one. A stage bounds
  // this by what it can spread over, which is why the number a stage works
  // with is this one rather than the one it asked with.
  [[nodiscard]] u32 requested_jobs() const;
};

// Creates every missing directory leading to `path`, and `path` itself
// when it names a directory rather than a file. A path that fails
// validation is left to the caller's own write to report.
base::Result<void, diag::Reported> ensure_directories(PipelineContext& ctx,
                                                      std::string_view path);

}  // namespace pipeline
