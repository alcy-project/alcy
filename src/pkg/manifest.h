// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <optional>
#include <string_view>

#include "diag/bag.h"
#include "diag/origin.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/mem/arena.h"
#include "pkg/version.h"
#include "pkg/version_req.h"
#include "source/source.h"

namespace pkg {

// Manifest file name looked up in package directories.
constexpr std::string_view MANIFEST_FILE_NAME = "alcy.toml";

// A declared binary target ([[bin]] table). `name` is empty when the
// table omits it and defaults to the package name. Views borrow arena
// storage owned by the caller of parse_manifest().
struct BinTarget {
  std::string_view name;
  std::string_view path;
  std::optional<diag::Origin> origin = std::nullopt;
};

// A library target: one optional table per package, naming the root
// module the way a bin names its entry file. Views borrow arena
// storage owned by the caller of parse_manifest().
struct LibTarget {
  std::string_view name;
  std::string_view path;
  std::optional<diag::Origin> origin = std::nullopt;
};

// Where a dependency comes from. `Path` is a local directory (the
// only resolved source today); `Registry` and `Git` parse and validate
// but resolve to an explicit "not implemented" until their fetchers
// land. `Unspecified` is an empty table, which the selection layer
// accepts only for the embedded standard library. Views borrow arena
// storage owned by the caller of parse_manifest().
enum class DependencySource : u8 {
  Path,
  Registry,
  Git,
  Unspecified,
};

struct Dependency {
  // The specifier as written, e.g. "alcy/std/*".
  std::string_view spec;
  // One segment (`foo`): a local directory aliased `foo`, exactly the
  // old shape. Two (`acme/hash`): package `hash` of owner `acme`, held
  // in `member` with `project` empty. Three (`acme/tools/cli`): package
  // `cli` of project `tools`. A project is selected with a trailing `/*`,
  // never bare: bare "alcy/std" is rejected at selection with the two
  // spellings it could mean.
  std::string_view owner;
  std::string_view project;
  std::string_view member;
  bool project_glob = false;
  // The namespace head the dependency binds under, from the table's
  // `as` key. Empty means the default: the project's name for a
  // member of one, the package's name otherwise.
  std::string_view as;
  DependencySource source = DependencySource::Unspecified;
  // Local directory for `Path`, repo-relative subpath for `Git`.
  std::string_view path;
  // The registry requirement as written (`1.2.x`,
  // `>=1.2.0, <1.5.0`); empty means latest.
  std::string_view version;
  // The requirement parsed into bounds, every one of which must hold.
  // Empty when `version` is.
  VersionReq version_req;
  std::string_view git;
  // At most one of branch, tag, rev; empty means the default branch.
  std::string_view git_ref_kind;
  std::string_view git_ref;
  std::string_view registry;
  // Legacy alias for one-segment entries, kept so existing manifests
  // keep meaning exactly what they meant.
  std::string_view name;
  std::optional<diag::Origin> origin = std::nullopt;
};

// Module set from the [modules] table. `include` lists module paths
// (`"utils/io"` maps to `utils/io.al` under the package root); a
// single `"*"` entry selects every discovered source file. `export`
// lists the public surface for library packages. Views borrow arena
// storage owned by the caller of parse_manifest().
struct ModuleSet {
  // True when the manifest declared [modules]. A package must declare it.
  bool present = false;
  const std::string_view* include = nullptr;
  u32 include_count = 0;
  const diag::Origin* include_origins = nullptr;
  bool wildcard = false;
  const std::string_view* exports = nullptr;
  u32 export_count = 0;
  std::optional<diag::Origin> origin = std::nullopt;
};

struct PackageManifest {
  std::string_view name;
  // The package's own version. `has_version` is false only while the
  // manifest spells `version.project = true`, which resolution fills;
  // `version_from_project` is then set until it does.
  Version version;
  bool has_version = false;
  bool version_from_project = false;
  // Optional edition string; empty when absent.
  std::string_view edition;
  // The owner, empty when the manifest declares none. Empty is a
  // value: it is the local, unowned package. `owner_from_project` marks
  // the `owner.project = true` spelling until resolution fills it.
  std::string_view owner;
  bool owner_from_project = false;
  // The license expression; the key is required, and the empty string
  // is how a package says it grants nothing. `license_from_project`
  // marks the `license.project = true` spelling until resolution fills
  // it.
  std::string_view license;
  bool license_from_project = false;
  // Arena-owned array, possibly empty.
  const Dependency* dependencies = nullptr;
  u32 dependency_count = 0;
  // Declared build targets ([[bin]] tables). A build emits a single binary;
  // additional entries are parsed for forward compatibility and rejected
  // by the pipeline with guidance.
  const BinTarget* bins = nullptr;
  u32 bin_count = 0;
  // The optional library target ([lib] table). Null when absent.
  const LibTarget* lib = nullptr;
  // Module membership from the [modules] table, which is required.
  ModuleSet modules;
  // Targets this package declares support for, from [package] targets.
  // A list of triples from the toolchain's known set; empty when the
  // key is absent.
  const std::string_view* targets = nullptr;
  u32 target_count = 0;
  const diag::Origin* target_origins = nullptr;
  std::optional<diag::Origin> targets_origin = std::nullopt;
  // CPU features the build promises the code may use, from the
  // [target] table's `features`. Names from the toolchain's per-arch
  // feature table; empty when the table is absent.
  const std::string_view* features = nullptr;
  u32 feature_count = 0;
  const diag::Origin* feature_origins = nullptr;
  // Specs this package seals to its project, from the optional [spec]
  // table (`project-only = [...]`); an arena-owned array, possibly
  // empty. An implementation of a sealed spec is refused outside the
  // declaring package's project.
  const std::string_view* project_only = nullptr;
  u32 project_only_count = 0;
  // Specs this package's seal lets it implement, from the same table
  // (`implement = [...]`): the implementing side of another package's
  // seal. An arena-owned array, possibly empty.
  const std::string_view* implement = nullptr;
  u32 implement_count = 0;
  std::optional<diag::Origin> document = std::nullopt;
  std::optional<diag::Origin> name_origin = std::nullopt;
  std::optional<diag::Origin> version_origin = std::nullopt;
  std::optional<diag::Origin> owner_origin = std::nullopt;
  std::optional<diag::Origin> license_origin = std::nullopt;
};

// A project manifest ([project] table): a named set of packages under one
// owner, addressed as `<owner>/<project>` with a member at
// `<owner>/<project>/<package>`. `packages` is an arena-owned array of
// member names. Views borrow arena storage owned by the caller of
// parse_project_manifest().
struct ProjectManifest {
  // The owner, empty when the project declares none. Dependency matching
  // compares it, so an owner-less project is a local build target rather
  // than an address.
  std::string_view owner;
  std::string_view name;
  // The project's own version, when it declares one. It exists to be
  // inherited: a member that spells `version.project = true` takes it.
  Version version;
  bool has_version = false;
  // The license expression members inherit; required, may be empty.
  std::string_view license;
  // Arena-owned array of project-relative member paths, possibly empty.
  const std::string_view* packages = nullptr;
  u32 package_count = 0;
  // The members `run` executes when given the project. Absent means the
  // project never opted in; present but empty means it opted into none.
  // Both are an error for `run`, which will not guess at a program list.
  const std::string_view* default_run = nullptr;
  u32 default_run_count = 0;
  bool has_default_run = false;
  std::optional<diag::Origin> document = std::nullopt;
  std::optional<diag::Origin> version_origin = std::nullopt;
  std::optional<diag::Origin> packages_origin = std::nullopt;
  std::optional<diag::Origin> default_run_origin = std::nullopt;
};

// Structural failure of a manifest assembled outside parse_manifest.
enum class ManifestError : u8 {
  EmptyName,
  MissingModules,
  NullDependencyArray,
  NullBinArray,
  NullModuleInclude,
  NullModuleExport,
  NullProjectOnly,
  NullImplement,
  EmptyDependencyName,
  EmptyDependencyPath,
  EmptyBinPath,
  EmptyLibPath,
  EmptyModuleEntry,
  EmptyProjectOnlyEntry,
  EmptyImplementEntry,
  UnresolvedInheritance,
  NameNotASegment,
};

// Pure structural verifier: pointer/count pairs agree and the strings
// parse_manifest guarantees are present. Its own output satisfies this;
// a manifest assembled directly (notably in tests) must pass it before
// crossing a public API. No I/O, no allocation, no bag writes, no input
// mutation.
base::Result<void, ManifestError> verify_manifest(
    const PackageManifest& manifest);

// Entry-point conversion helper: emits `manifest '<name>': <detail>`
// (code 1001, the manifest semantic range) into bag. Verifiers stay
// pure; this is how an entry turns their structured failure into a
// diagnostic.
void report_manifest_error(ManifestError error,
                           std::string_view name,
                           diag::DiagBag& bag);

// Parses manifest bytes; all strings reference arena copies. `file` backs
// spans for syntax errors (pass source::UNKNOWN_FILE when unknown).
// Parses one `--deps` fragment with the same grammar as a
// [dependencies] entry: either a bare specifier (`alcy/std/*`) or
// `specifier = { ... }` with an optional value table. A bare key without
// quotes is quoted before parsing, so slashes need no escaping.
base::Result<Dependency, diag::Reported> parse_dependency_flag(
    diag::DiagBag& bag,
    mem::Arena& arena,
    std::string_view fragment,
    std::optional<diag::Origin> origin = std::nullopt);

base::Result<PackageManifest, diag::Reported> parse_manifest(
    std::string_view bytes,
    std::string_view filename,
    source::FileId file,
    diag::DiagBag& bag,
    mem::Arena& arena);

// Why a member's inherited key cannot be filled.
enum class InheritError : u8 {
  ProjectVersionMissing,
};

// Fills each `X.project = true` key of `member` from `project` and clears
// the marker: `owner`, `license`, and `version`. The caller has
// established that the package is a member; a manifest with no marker
// is left alone, and a member that keeps a literal keeps it. Pure.
// After this, `verify_manifest` accepts the result.
base::Result<void, InheritError> inherit_from_project(
    PackageManifest& member,
    const ProjectManifest& project);

// Entry-point conversion helper: emits `manifest '<name>': <detail>`
// (code 1001, the manifest semantic range) into bag. The member's
// inheritance marker is the primary origin when the member carries
// one, and the project manifest is related where the failure is the
// project's missing key.
void report_inherit_error(InheritError error,
                          const PackageManifest& member,
                          const ProjectManifest& project,
                          std::string_view name,
                          diag::DiagBag& bag);

// Structural failure of a project manifest assembled outside
// parse_project_manifest. Mirrors ManifestError for the [project] shape:
// pointer/count pairs agree, required strings are present, and the
// member list holds unique non-empty names.
enum class ProjectError : u8 {
  EmptyName,
  NullPackageArray,
  EmptyPackageEntry,
  BadPackageEntry,
  DuplicatePackageEntry,
  DuplicatePackageName,
  NullDefaultRunArray,
  EmptyDefaultRunEntry,
  DuplicateDefaultRunEntry,
  DefaultRunNotAMember,
};

// Pure structural verifier for project manifests. Its own output satisfies
// this; a manifest assembled directly (notably in tests) must pass it
// before crossing a public API. No I/O, no allocation, no bag writes,
// no input mutation.
base::Result<void, ProjectError> verify_project_manifest(
    const ProjectManifest& manifest);

// Entry-point conversion helper: emits `manifest '<name>': <detail>`
// (code 1001, the manifest semantic range) into bag. Verifiers stay
// pure; this is how an entry turns their structured failure into a
// diagnostic.
void report_project_error(ProjectError error,
                          std::string_view name,
                          diag::DiagBag& bag);

// What an `alcy.toml`-shaped file opens with, for callers that have
// to choose a parser before running one, or to decide whether a
// manifest is theirs at all. `Unknown` covers a syntax error and a
// file with neither identity table; the parser reports the detail
// when the caller runs one.
enum class ManifestKind : u8 {
  Package,
  Project,
  Unknown,
};

ManifestKind probe_manifest_kind(std::string_view bytes);

// The name a project member is addressed by: the last segment of its
// project-relative path, which is also the name its own manifest must
// carry. Pure.
std::string_view project_member_name(std::string_view path);

// Parses project manifest bytes; all strings reference arena copies.
// `file` backs spans for syntax errors (pass source::UNKNOWN_FILE when
// unknown). A manifest holding [package] is rejected as the wrong kind,
// the way parse_manifest rejects one holding [project].
base::Result<ProjectManifest, diag::Reported> parse_project_manifest(
    std::string_view bytes,
    std::string_view filename,
    source::FileId file,
    diag::DiagBag& bag,
    mem::Arena& arena);

}  // namespace pkg
