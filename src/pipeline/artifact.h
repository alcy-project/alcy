// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "analyzer/resolve.h"
#include "base/hash.h"
#include "diag/bag.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "path/path.h"
#include "pipeline/cache.h"
#include "pipeline/emit_mode.h"
#include "pipeline/pipeline_context.h"
#include "pkg/manifest.h"
#include "pkg/toolchain.h"
#include "source/source.h"
#include "testgen/driver.h"
#include "testgen/tests.h"

namespace pipeline {

struct BuildProgressObserver;

// Which artifact a build produces: a runnable binary, or a library a
// dependent resolves against.
enum class ArtifactKind : u8 {
  Bin,
  Lib,
};

// Resolved build artifact: the module tree plus its source count, its
// name, and its kind. Shared by check, build, and run; callers report
// and map failures to their own result codes. `name` borrows manifest
// arena storage through the caller's PipelineContext, so it stays
// valid as long as the context outlives the artifact.
struct Artifact {
  analyzer::ModuleTree tree;
  usize file_count = 0;
  std::string_view name;
  ArtifactKind kind = ArtifactKind::Bin;
  // Where a default build writes: the suite member's directory under
  // the suite's `out/<target>/`, or the package's `out/<target>/`. Set
  // by resolve_artifacts.
  std::optional<path::Path> output_dir;
  // The `out/` directory the build cache sits under: the package's own,
  // or the enclosing suite's. The cache keys on the triple, so every
  // target stores into the one shared directory.
  std::optional<path::Path> cache_dir;
  // The objects a link needs beside this package's own: the
  // dependencies a summary answered for.
  std::vector<std::string> linked_objects;
  // Source files that belong to this artifact's closure.
  std::vector<source::FileId> closure_ids;
};

// The loaded sources with their content digests, in file-id order: what
// the run cache's key and the IR writer's identity both hash. A file the
// run read to plan the build holds an empty slot - no lowered form
// reads it - but keeps its place, because spans name files by index.
struct SourceFiles {
  std::vector<std::string_view> names;
  std::vector<base::Digest128> hashes;
};

SourceFiles source_file_table(PipelineContext& ctx,
                              std::span<const source::FileId> ids);

// Emits the missing-entry-point diagnostic when a binary artifact
// declares no free `main`, and answers whether the artifact can go on.
// A library needs no entry point; a binary without one reaches the
// linker, whose failure names the tool rather than the declaration.
bool check_entry_point(PipelineContext& ctx, const Artifact& target);

// The suite a package sits inside: its root, its manifest, and the
// suite-relative path the package's directory has there.
struct EnclosingSuite {
  path::Path root;
  pkg::SuiteManifest manifest;
  std::string member;
};

// `owner/name`, or `name` when the suite declares no owner.
std::string suite_spelling(const pkg::SuiteManifest& suite);

// Whether the suite's member list names the directory.
bool suite_lists_member(const pkg::SuiteManifest& suite,
                        std::string_view member);

// The suite a package directory sits in, when one does: the walk climbs
// from the directory to the nearest suite manifest, which has to list
// the directory for the suite to take it. Nothing when the nearest
// manifest belongs to a package or there is none.
std::optional<EnclosingSuite> find_enclosing_suite(
    PipelineContext& ctx,
    const path::Path& package_dir);

// Whether the suite lists that member path.
bool suite_lists_member(const pkg::SuiteManifest& suite,
                        std::string_view member);

// Walks from the package directory's parent to the filesystem root,
// looking for the nearest manifest. A suite manifest is returned; a
// package manifest ends the walk, because a package is not a suite.
// Diagnostics go to the bag; no value means the package is standalone,
// or that the walk reported an error.
std::optional<EnclosingSuite> find_enclosing_suite(
    PipelineContext& ctx,
    const path::Path& package_dir);

// A manifest probe result: `found` with a loaded manifest, or absent
// when the raw input has no alcy.toml. Path errors are emitted to the
// bag and reported as a failed probe.
struct ManifestProbe {
  bool found = false;
  path::Path root;
  source::FileId manifest = source::UNKNOWN_FILE;
  std::string manifest_name;
};

// Probes a raw cli input for a package manifest and loads it. An input
// without one is reported here, because "build, check, and run all need
// a manifest" is a pipeline fact and three commands writing that message
// three ways is three chances to disagree. `file_hint` selects the
// wording for a command that also accepts a single file with `--file`;
// only `check` does.
base::Result<ManifestProbe, diag::Reported> require_package_manifest(
    PipelineContext& ctx,
    std::string_view raw,
    bool file_hint);

// The packages a command applies to: one when the path names a package,
// every listed member when it names a suite. Kept in one place so a
// command cannot disagree with another about what a suite argument means.
struct TargetSet {
  bool is_suite = false;
  pkg::SuiteManifest suite;
  std::vector<ManifestProbe> members;
};

// Resolves `raw` into a target set. A suite is parsed, verified, and
// checked for members here, so commands only have to loop over `members`.
base::Result<TargetSet, diag::Reported> resolve_targets(PipelineContext& ctx,
                                                        std::string_view raw,
                                                        bool file_hint);

// Which declared artifacts resolution returns. A run wants the binary
// alone: a library it will not execute is not its business, so one
// the module selection leaves out must not refuse the run.
enum class ArtifactScope : u8 {
  All,
  BinOnly,
};

// A package reading the run cache served before the frontend ran: the
// lowered package the entry held, and the cache location its key names
// (the object cache sits beside it). A caller that receives one skips
// the frontend for the target it serves.
struct CachedFrontBuild {
  std::unique_ptr<lowering::LoweredPackage> package;
  FrontCache front;
};

// Parses the manifest and resolves the artifacts `scope` names: the
// binary first when one exists, then the library. Shared by build,
// check, and run; the manifest views borrow the context arena. When
// `package_name_out` is not null the manifest's package name is written
// to it (a copy, so it outlives the arena's other uses). A caller that
// also passes `cached_out` lets the resolution stop after discovery for
// a package whose run-cache entry answers: the parsed and resolved
// frontend the cache makes redundant is not run, and the lowered
// package arrives in `cached_out` with `mode` deciding the entry the
// key names.
base::Result<std::vector<Artifact>, diag::Reported> resolve_artifacts(
    PipelineContext& ctx,
    const path::Path& root,
    source::FileId manifest_file,
    std::string_view manifest_name,
    ArtifactScope scope,
    std::string* package_name_out = nullptr,
    EmitMode mode = EmitMode::Executable,
    std::optional<CachedFrontBuild>* cached_out = nullptr,
    std::vector<Artifact>* recovered_out = nullptr);

// A package resolved for testing: the module tree a test run enters
// through, and the tests the tree's driver calls, in the order the driver
// numbers them. The entry module is the synthesized driver, so the
// package's own modules keep the names their files have rather than the
// names a target gives them.
struct TestPackage {
  Artifact artifact;
  std::vector<testgen::TestCase> tests;
};

// Resolves a package's tests: the modules its manifest selects with their
// `#[test] fn`s gathered from groups, and a driver module that calls
// them. A package needs no target to be tested, which is why this does not
// go through resolve_artifacts. `execution` decides how the driver
// reaches the tests, and the driver is part of the tree, so it is read
// here rather than by the caller.
base::Result<TestPackage, diag::Reported> resolve_test_package(
    PipelineContext& ctx,
    const path::Path& root,
    source::FileId manifest_file,
    std::string_view manifest_name,
    testgen::Execution execution,
    const BuildProgressObserver* progress = nullptr);

// The directory a verb acts on: the one named on the command line, or,
// when none was, the nearest one at or above the working directory that
// holds an alcy.toml. A manifest that exists but cannot be read stops
// the walk rather than being stepped over.
base::Result<path::Path, diag::Reported> manifest_directory(
    PipelineContext& ctx,
    std::string_view raw);

// Loads `.alcy/toolchain.toml` beside the package root. An absent file
// means defaults; a corrupt one lands in the bag.
base::Result<pkg::Toolchain, diag::Reported> load_toolchain(
    PipelineContext& ctx,
    const path::Path& root);

}  // namespace pipeline
