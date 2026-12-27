// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pipeline/artifact.h"

#include <algorithm>
#include <cstdlib>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "analyzer/resolve.h"
#include "analyzer/summary.h"
#include "ast/ast.h"
#include "base/hash.h"
#include "codegen/target.h"
#include "debug/dcheck.h"
#include "diag/bag.h"
#include "diag/origin.h"
#include "diag/span.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/debug/profiler/profile_scope.h"
#include "fpag/io/file_handle.h"
#include "fpag/io/io_util.h"
#include "i18n/messages.h"
#include "ir/deserialize.h"
#include "ir/write_input.h"
#include "path/path.h"
#include "pipeline/build.h"
#include "pipeline/cache.h"
#include "pipeline/config_lookup.h"
#include "pipeline/dependencies.h"
#include "pipeline/diag_code.h"
#include "pipeline/embedded_std.h"
#include "pipeline/emit_mode.h"
#include "pipeline/frontend.h"
#include "pipeline/modules.h"
#include "pipeline/parse.h"
#include "pipeline/parsed_file.h"
#include "pipeline/pipeline.h"
#include "pipeline/pipeline_context.h"
#include "pipeline/std_select.h"
#include "pipeline/std_stage.h"
#include "pkg/arena_copy.h"
#include "pkg/config.h"
#include "pkg/manifest.h"
#include "pkg/toolchain.h"
#include "source/source.h"
#include "target/feature.h"
#include "testgen/driver.h"
#include "testgen/tests.h"

namespace pipeline {

SourceFiles source_file_table(PipelineContext& ctx,
                              std::span<const source::FileId> ids) {
  SourceFiles files;
  u32 max_id = 0;
  for (const source::FileId id : ids) {
    if (id != source::UNKNOWN_FILE && id + 1 > max_id) {
      max_id = id + 1;
    }
  }
  files.names.resize(max_id);
  files.hashes.resize(max_id);
  for (const source::FileId id : ids) {
    if (id == source::UNKNOWN_FILE || id >= files.names.size()) {
      continue;
    }
    if (std::find(ctx.plan_files.begin(), ctx.plan_files.end(), id) !=
        ctx.plan_files.end()) {
      continue;
    }
    if (!files.names[id].empty() || files.hashes[id] != base::Digest128{}) {
      continue;
    }
    files.names[id] = ctx.sources.name(id).value_or(std::string_view{});
    files.hashes[id] = ctx.sources.digest(id);
  }
  return files;
}

namespace {

// What a test run's entry module is filed under. Nothing on disk is
// discovered by this name: the driver is synthesized once the package's
// files are in, and it is named after the package because one source
// manager may resolve more than one.
std::string driver_file_name(std::string_view package) {
  std::string name(package);
  name += "-test.al";
  return name;
}

template <i18n::Key K, typename... Args>
u32 emit_artifact(diag::DiagBag& bag,
                  const std::optional<diag::Origin>& primary,
                  const std::optional<diag::Origin>& related,
                  std::string_view related_message,
                  Args&&... args) {
  diag::DiagnosticBuilder builder = bag.build<K>(std::forward<Args>(args)...);
  if (primary.has_value()) {
    builder.primary(*primary);
  }
  if (related.has_value()) {
    builder.related(*related, related_message);
  }
  return builder.emit();
}

std::string_view declared_here(const diag::DiagBag& bag) {
  return i18n::text<i18n::Key::PipelineDeclaredHere>(bag.language());
}

std::optional<diag::Origin> targets_origin_of(const pkg::PackageManifest& m) {
  if (m.targets_origin.has_value()) {
    return m.targets_origin;
  }
  return m.document;
}

}  // namespace

bool check_entry_point(PipelineContext& ctx, const Artifact& target) {
  // A hosted binary links `main`; a freestanding one can be entered by
  // the program's own `#[mangle(never)] fn _start` instead.
  if (target.kind == ArtifactKind::Lib || has_free_main(ctx, target.tree) ||
      (ctx.freestanding && has_user_start(ctx, target.tree))) {
    return true;
  }
  const u32 index = ctx.bag.emit<i18n::Key::PipelineNoEntryPoint>(
      DiagCode::NoEntryPoint, target.name);
  (void)index;
  return false;
}

base::Result<ManifestProbe, diag::Reported> require_package_manifest(
    PipelineContext& ctx,
    std::string_view raw,
    bool file_hint) {
  PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(ctx.profiler, "manifest",
                                           "frontend");
  base::Result<path::Path, path::PathError> dir = path::Path::from_native(raw);
  if (dir.is_err()) {
    const u32 index =
        ctx.bag.emit<i18n::Key::PipelineInvalidTarget>(DiagCode::IoError, raw);
    (void)index;
    return base::make_err(diag::Reported{});
  }
  path::Path root = std::move(dir).unwrap();
  // The directory is the first fact. A path that names nothing has no
  // manifest question to answer, and one that names a file cannot hold
  // one; only a real directory can be missing its manifest.
  if (!io::is_dir(std::string(root.as_view()))) {
    if (io::is_file(std::string(root.as_view()))) {
      const u32 index = ctx.bag.emit<i18n::Key::PipelineNotADirectory>(
          DiagCode::NotADirectory, raw);
      (void)index;
    } else {
      const u32 index = ctx.bag.emit<i18n::Key::PipelineNoSuchDirectory>(
          DiagCode::NoSuchDirectory, raw);
      (void)index;
    }
    return base::make_err(diag::Reported{});
  }
  // The manifest is read where the command line named it, when it did;
  // the root stays where the run found it, so every path inside the
  // manifest - modules, dependencies, project members - resolves against
  // the root and `.alcy/` is looked up beside it.
  const path::Path manifest_path =
      ctx.manifest.empty() ? root.join(pkg::MANIFEST_FILE_NAME)
                           : path::Path::from_native(ctx.manifest).unwrap();
  base::Result<source::FileId, source::SourceError> manifest =
      ctx.sources.load(manifest_path.as_view());
  if (manifest.is_err()) {
    const source::SourceError error = std::move(manifest).unwrap_err();
    // A manifest that cannot be opened is a different refusal from one
    // that is not there: the file exists, and the failure is on the
    // reader's side. A manifest the command line named is a read
    // failure either way - naming it, not a search that came up empty.
    if (!ctx.manifest.empty() || error != source::SourceError::NotFound) {
      const u32 index = ctx.bag.emit<i18n::Key::PipelineCannotReadManifest>(
          DiagCode::CannotReadManifest, manifest_path.as_view());
      (void)index;
      return base::make_err(diag::Reported{});
    }
    // Naming the artifact is the useful part; when there is none, saying
    // "current directory" reads better than saying ".".
    const bool current = root == ".";
    if (file_hint) {
      if (current) {
        const u32 index = ctx.bag.emit<
            i18n::Key::PipelineNoManifestWithFileHintInCurrentDirectory>(
            DiagCode::NoManifest);
        (void)index;
      } else {
        const u32 index =
            ctx.bag.emit<i18n::Key::PipelineNoManifestWithFileHint>(
                DiagCode::NoManifest, raw);
        (void)index;
      }
    } else if (current) {
      const u32 index =
          ctx.bag.emit<i18n::Key::PipelineNoManifestInCurrentDirectory>(
              DiagCode::NoManifest);
      (void)index;
    } else {
      const u32 index = ctx.bag.emit<i18n::Key::PipelineNoManifest>(
          DiagCode::NoManifest, raw);
      (void)index;
    }
    return base::make_err(diag::Reported{});
  }
  const source::FileId loaded = std::move(manifest).unwrap();
  return base::make_ok(ManifestProbe{true, std::move(root), loaded,
                                     std::string(manifest_path.as_view())});
}

base::Result<TargetSet, diag::Reported> resolve_targets(PipelineContext& ctx,
                                                        std::string_view raw,
                                                        bool file_hint) {
  base::Result<ManifestProbe, diag::Reported> probe =
      require_package_manifest(ctx, raw, file_hint);
  if (probe.is_err()) {
    return base::make_err(std::move(probe).unwrap_err());
  }
  ManifestProbe found = std::move(probe).unwrap();
  TargetSet targets;
  const std::optional<std::string_view> bytes =
      ctx.sources.bytes(found.manifest);
  const bool is_project =
      bytes.has_value() &&
      pkg::probe_manifest_kind(*bytes) == pkg::ManifestKind::Project;
  if (!is_project) {
    targets.members.push_back(std::move(found));
    return base::make_ok(std::move(targets));
  }

  base::Result<pkg::ProjectManifest, diag::Reported> parsed =
      pkg::parse_project_manifest(*bytes, found.manifest_name, found.manifest,
                                  ctx.bag, ctx.arena);
  if (parsed.is_err()) {
    return base::make_err(std::move(parsed).unwrap_err());
  }
  targets.is_project = true;
  targets.project = std::move(parsed).unwrap();
  base::Result<void, pkg::ProjectError> verified =
      pkg::verify_project_manifest(targets.project);
  if (verified.is_err()) {
    pkg::report_project_error(std::move(verified).unwrap_err(),
                              found.manifest_name, ctx.bag);
    return base::make_err(diag::Reported{});
  }
  if (targets.project.package_count == 0) {
    const u32 index = ctx.bag.emit<i18n::Key::PipelineProjectEmpty>(
        DiagCode::NoTargets, found.manifest_name);
    (void)index;
    return base::make_err(diag::Reported{});
  }
  for (u32 i = 0; i < targets.project.package_count; ++i) {
    base::Result<ManifestProbe, diag::Reported> member =
        require_package_manifest(
            ctx, found.root.join(targets.project.packages[i]).as_view(), false);
    if (member.is_err()) {
      return base::make_err(std::move(member).unwrap_err());
    }
    targets.members.push_back(std::move(member).unwrap());
  }
  return base::make_ok(std::move(targets));
}

namespace {

bool project_file_exists(std::string_view path) {
  io::FileHandle probe;
  return probe.open(path, io::FileAccess::Read);
}

// The process's own directory, absolute. Empty when it cannot be
// read.
std::string project_current_dir_path() {
  return io::current_working_directory();
}

// Last segment of a path spelling, for the member path. Empty for
// roots and ".".
std::string_view project_dir_basename(std::string_view dir) {
  if (dir.empty() || dir == "." || dir == "..") {
    return {};
  }
  const usize slash = dir.rfind(path::DEFAULT_PATH_SEPARATOR);
  if (slash == std::string_view::npos) {
    return dir;
  }
  return dir.substr(slash + 1);
}

}  // namespace

std::string project_spelling(const pkg::ProjectManifest& project) {
  if (project.owner.empty()) {
    return std::string(project.name);
  }
  return std::string(project.owner) + "/" + std::string(project.name);
}

bool project_lists_member(const pkg::ProjectManifest& project,
                          std::string_view member) {
  for (u32 i = 0; i < project.package_count; ++i) {
    if (project.packages[i] == member) {
      return true;
    }
  }
  return false;
}

std::optional<EnclosingProject> find_enclosing_project(
    PipelineContext& ctx,
    const path::Path& package_dir) {
  path::Path at = package_dir;
  std::string member(project_dir_basename(at.as_view()));
  if (member.empty()) {
    // "." has no basename in its spelling; the process's own directory
    // is where it is, and it anchors the walk.
    base::Result<path::Path, path::PathError> cwd =
        path::Path::from_native(project_current_dir_path());
    if (cwd.is_err()) {
      return std::nullopt;
    }
    at = std::move(cwd).unwrap();
    member = std::string(project_dir_basename(at.as_view()));
  }
  at = at.parent();
  while (true) {
    const path::Path manifest_path = at.join(pkg::MANIFEST_FILE_NAME);
    if (project_file_exists(manifest_path.as_view())) {
      std::string bytes;
      (void)io::try_read_file(std::string(manifest_path.as_view()), bytes);
      switch (pkg::probe_manifest_kind(bytes)) {
        case pkg::ManifestKind::Project: {
          base::Result<pkg::ProjectManifest, diag::Reported> parsed =
              pkg::parse_project_manifest(bytes, manifest_path.as_view(),
                                          source::UNKNOWN_FILE, ctx.bag,
                                          ctx.arena);
          if (parsed.is_err()) {
            return std::nullopt;
          }
          pkg::ProjectManifest project = std::move(parsed).unwrap();
          base::Result<void, pkg::ProjectError> verified =
              pkg::verify_project_manifest(project);
          if (verified.is_err()) {
            pkg::report_project_error(std::move(verified).unwrap_err(),
                                      manifest_path.as_view(), ctx.bag);
            return std::nullopt;
          }
          return EnclosingProject{std::move(at), project, std::move(member)};
        }
        case pkg::ManifestKind::Package: return std::nullopt;
        case pkg::ManifestKind::Unknown:
          // Report through the project parser: the nearest manifest is
          // the one the walk would have joined.
          (void)pkg::parse_project_manifest(bytes, manifest_path.as_view(),
                                            source::UNKNOWN_FILE, ctx.bag,
                                            ctx.arena);
          return std::nullopt;
      }
    }
    const path::Path parent = at.parent();
    if (parent == at) {
      return std::nullopt;
    }
    member.insert(0, "/");
    member.insert(0, project_dir_basename(at.as_view()));
    at = parent;
  }
}

namespace {

// A package's sources after discovery, staging, parsing, and selection:
// everything every artifact resolves against. None of that work depends
// on an artifact - only the entry file and the directory names are read
// relative to - so it happens once and this owns the storage the targets
// borrow while they read it.
struct PackageSources {
  ParsedFiles parsed;
  std::vector<analyzer::ParsedModule> prelude;
  std::vector<analyzer::ModuleInput> selection;
  // The package's modules named the way the tree holds them, for a
  // package that stages itself as an embedded member: the same files as
  // `selection`, behind the member's own root. Empty otherwise, when the
  // tree holds `selection` as it is. These inputs are not in `prelude`
  // yet: a run splices them first and appends them afterwards, so that the
  // prelude names the items the splice wrote.
  std::vector<analyzer::ModuleInput> staged_member;
  // The path dependencies' modules, appended in resolution order.
  // `dependencies` holds spans into this vector, so nothing resizes
  // it once the last module is in: the targets borrow the spans for
  // as long as they resolve.
  std::vector<analyzer::ParsedModule> dependency_modules;
  // The generic items each dependency's summary named but could not
  // spell. The module inputs borrow these, so nothing resizes them
  // once the last module is in.
  std::vector<std::vector<std::string_view>> summary_generic_names;
  std::vector<analyzer::DependencyPackage> dependencies;
  // Every package's spec policy: the root's, each path dependency's,
  // and each selected staged member's, in that order. The tree borrows
  // the rows while it is checked.
  std::vector<analyzer::PackagePolicy> policies;
  usize file_count = 0;
  // Source files that belong to this package build.
  std::vector<source::FileId> closure_ids;
};

// The package's declared targets are a contract on its dependency
// graph: a dependency that does not declare the target being built for
// says nothing about whether it works there, so building it is refused
// unless the caller asked to be told rather than stopped. False when
// the contract is violated and the violation was not downgraded.
bool check_target_contract(PipelineContext& ctx,
                           const pkg::PackageManifest& manifest,
                           const DependencyClosure& dependencies) {
  const auto declares_target = [](const pkg::PackageManifest& target_manifest,
                                  std::string_view triple) {
    for (u32 i = 0; i < target_manifest.target_count; ++i) {
      if (target_manifest.targets[i] == triple) {
        return true;
      }
    }
    return false;
  };
  const std::string_view requested = ctx.target.triple;
  const bool relax = ctx.allow_unsupported_targets;
  bool contract_ok = true;
  if (manifest.target_count > 0 && !declares_target(manifest, requested)) {
    if (relax) {
      (void)emit_artifact<i18n::Key::PipelineUndeclaredTargetWarn>(
          ctx.bag, targets_origin_of(manifest), std::nullopt, {},
          DiagCode::UndeclaredTarget, requested);
    } else {
      (void)emit_artifact<i18n::Key::PipelineUndeclaredTarget>(
          ctx.bag, targets_origin_of(manifest), std::nullopt, {},
          DiagCode::UndeclaredTarget, requested);
    }
    contract_ok = false;
  }
  for (const LoadedDependency& dependency : dependencies) {
    if (dependency.manifest.target_count == 0) {
      continue;  // No declaration: no opinion, no contract.
    }
    if (declares_target(dependency.manifest, requested)) {
      continue;
    }
    if (relax) {
      (void)
          emit_artifact<i18n::Key::PipelineDependencyTargetNotDeclaredWarning>(
              ctx.bag, targets_origin_of(dependency.manifest),
              dependency.declaration, declared_here(ctx.bag),
              DiagCode::DependencyTargetNotDeclared, dependency.manifest.name,
              requested);
    } else {
      (void)emit_artifact<i18n::Key::PipelineDependencyTargetNotDeclared>(
          ctx.bag, targets_origin_of(dependency.manifest),
          dependency.declaration, declared_here(ctx.bag),
          DiagCode::DependencyTargetNotDeclared, dependency.manifest.name,
          requested);
    }
    contract_ok = false;
  }
  return contract_ok || relax;
}

// Discovers, stages, parses, and selects the whole package, with
// every path dependency it declares loaded from source into the
// same closed world.
//
// `member` names the embedded project member this package's directory is a
// copy of, when it is one: the package is then staged as that member
// rather than beside it, so its own modules are the ones the tree holds
// under the member's name and the embedded copy is not staged at all.
//
// A caller that passes `cached_out` lets the run cache answer before the
// parse: the file table this point computes is the one the entry keys
// on, and a hit hands back the lowered package with the parse and the
// name resolution below undone. `mode` decides the entry the key names.
base::Result<PackageSources, diag::Reported> collect_package_sources(
    PipelineContext& ctx,
    const path::Path& root,
    const pkg::PackageManifest& manifest,
    std::string_view member,
    EmitMode mode,
    source::FileId manifest_file,
    const path::Path& cache_dir,
    const EnclosingProject* enclosing_project,
    std::optional<CachedFrontBuild>* cached_out,
    bool tolerate_errors = false) {
  // Path dependencies load first: a dependency's own manifest names
  // standard-library members, and the selection below covers the
  // whole closure rather than this manifest alone. The project the
  // package sits in rides along: a member's project specifier with no
  // source names it, and the loader reads the sibling from there.
  base::Result<DependencyClosure, diag::Reported> resolved =
      resolve_dependencies(ctx, root, manifest, enclosing_project);
  if (resolved.is_err() || ctx.bag.has_errors()) {
    return base::make_err(diag::Reported{});
  }
  const DependencyClosure dependencies = std::move(resolved).unwrap();

  if (!check_target_contract(ctx, manifest, dependencies)) {
    return base::make_err(diag::Reported{});
  }

  base::Result<pipeline::DiscoveredSources, diag::Reported> discovered = [&] {
    PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(ctx.profiler, "discover",
                                             "frontend");
    return pipeline::discover_sources(root.as_view(), ctx.sources, ctx.bag);
  }();
  if (discovered.is_err()) {
    return base::make_err(diag::Reported{});
  }
  const pipeline::DiscoveredSources found = std::move(discovered).unwrap();

  // Every manifest the closure holds selects the staged members:
  // this package's and each dependency's, merged, so a package
  // that needs another names it and the selection holds the edge.
  std::vector<pkg::Dependency> closure_deps;
  closure_deps.reserve(manifest.dependency_count);
  for (u32 i = 0; i < manifest.dependency_count; ++i) {
    closure_deps.push_back(manifest.dependencies[i]);
    // The command line's `--alias` renames the head a root dependency
    // binds under: the command line overrides the manifest, the way
    // its other overrides do, and a dependency's own manifest line
    // keeps its spelling.
    for (const std::string& alias : ctx.alias_list) {
      const usize eq = alias.find('=');
      if (eq != std::string::npos &&
          alias.substr(0, eq) == closure_deps.back().spec) {
        closure_deps.back().as = pkg::copy_str(ctx.arena, alias.substr(eq + 1));
      }
    }
  }
  for (const LoadedDependency& dependency : dependencies) {
    for (u32 i = 0; i < dependency.manifest.dependency_count; ++i) {
      closure_deps.push_back(dependency.manifest.dependencies[i]);
    }
  }
  // The closure's dependencies select the staged members; anything
  // unselected is absent, not merely out of scope.
  base::Result<StdSelection, diag::Reported> selected = [&] {
    PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(ctx.profiler, "select",
                                             "frontend");
    return resolve_std_selection(
        closure_deps,
        enclosing_project != nullptr ? enclosing_project->manifest.owner
                                     : std::string_view{},
        enclosing_project != nullptr ? enclosing_project->manifest.name
                                     : std::string_view{},
        ctx.bag);
  }();
  if (selected.is_err() || ctx.bag.has_errors()) {
    return base::make_err(diag::Reported{});
  }
  StdSelection selection = std::move(selected).unwrap();
  // A member under test stages its own files below, so the embedded copy
  // of that member is dropped: staging both would name one module twice.
  // Everything else the closure selected stays, because a member reaches
  // the members it depends on the same way any package does.
  if (!member.empty()) {
    selection.members.erase(
        std::remove(selection.members.begin(), selection.members.end(), member),
        selection.members.end());
  }

  // A package root is one name in the tree: two dependencies behind
  // one identity, a dependency named like the package that loads it,
  // or one named like a staged member would open two roots under a
  // single spelling. The loader names the collision here, where the
  // fix - renaming one of them - is obvious.
  std::vector<std::string_view> identities;
  identities.reserve(dependencies.size());
  for (const LoadedDependency& dependency : dependencies) {
    // A flat dependency's `as` renames the head it binds under: the
    // identity is the head, and no second segment sits behind it. A
    // project member keeps its package name, which the project head
    // qualifies.
    const std::string identity =
        dependency.project.empty() && !dependency.alias.empty()
            ? std::string(dependency.alias)
            : package_identity(dependency.manifest.name);
    identities.push_back(pkg::copy_str(ctx.arena, identity));
  }
  for (usize i = 0; i < identities.size(); ++i) {
    if (identities[i] == manifest.name) {
      (void)emit_artifact<i18n::Key::PipelineDependencyClashesWithPackage>(
          ctx.bag, dependencies[i].declaration, manifest.name_origin,
          declared_here(ctx.bag), DiagCode::DependencyIdentityClash,
          identities[i]);
      return base::make_err(diag::Reported{});
    }
    for (usize j = 0; j < i; ++j) {
      if (identities[i] == identities[j]) {
        (void)emit_artifact<i18n::Key::PipelineDependencyClashesWithDependency>(
            ctx.bag, dependencies[i].declaration, dependencies[j].declaration,
            i18n::text<i18n::Key::PipelineFirstDeclaredHere>(
                ctx.bag.language()),
            DiagCode::DependencyIdentityClash, identities[i]);
        return base::make_err(diag::Reported{});
      }
    }
    for (std::string_view member : selection.members) {
      if (identities[i] == member) {
        std::optional<diag::Origin> member_origin;
        for (const pkg::Dependency& dep : closure_deps) {
          if (!dep.project_glob && dep.member == member) {
            member_origin = dep.origin;
            break;
          }
        }
        (void)emit_artifact<i18n::Key::PipelineDependencyClashesWithStdMember>(
            ctx.bag, dependencies[i].declaration, member_origin,
            declared_here(ctx.bag), DiagCode::DependencyIdentityClash,
            identities[i], identities[i]);
        return base::make_err(diag::Reported{});
      }
    }
  }
  // `std_prelude` snapshots `selection.members` for its cache, which is
  // why the selection is moved once and the bindings are named rather
  // than dropped at the call.
  const std::span<const analyzer::ModuleInput> prelude = [&] {
    PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(ctx.profiler, "std-stage",
                                             "frontend");
    return std_prelude(ctx, selection);
  }();
  // Every file the closure checks is counted once: the package's
  // own and each dependency's, and the source manager hands one id
  // to a file two of them share.
  std::vector<source::FileId> closure_ids;
  closure_ids.reserve(found.files.size());
  closure_ids.insert(closure_ids.end(), found.files.begin(), found.files.end());
  for (const LoadedDependency& dependency : dependencies) {
    closure_ids.insert(closure_ids.end(), dependency.files.begin(),
                       dependency.files.end());
  }
  std::sort(closure_ids.begin(), closure_ids.end());
  closure_ids.erase(std::unique(closure_ids.begin(), closure_ids.end()),
                    closure_ids.end());
  std::vector<source::FileId> parse_ids = closure_ids;
  parse_ids.reserve(parse_ids.size() + prelude.size());
  for (const analyzer::ModuleInput& input : prelude) {
    parse_ids.push_back(input.id);
  }
  // The result owns the ids from here on: the cache key and the parse
  // below read them through it, and either answer carries them out.
  PackageSources sources;
  sources.file_count = closure_ids.size();
  sources.closure_ids = std::move(parse_ids);
  // The run cache can answer here for a package with the one binary
  // target: the file table this point computes is the one the entry
  // keys on - discovery has loaded the package's files, the staged
  // prelude is in, and nothing after this point loads another - so a
  // hit hands back the lowered package and the parse and the name
  // resolution below are work a cache hit discards.
  if (cached_out != nullptr && !ctx.no_cache && manifest.bin_count == 1 &&
      manifest.lib == nullptr) {
    const SourceFiles discovered = source_file_table(ctx, sources.closure_ids);
    const ir::FileTable files{.names = discovered.names,
                              .hashes = discovered.hashes};
    const base::Digest128 identity =
        ir::identity_digest(files, ctx.target.width, ctx.version);
    std::vector<std::string_view> feature_views;
    feature_views.reserve(ctx.features.size());
    for (const std::string& feature : ctx.features) {
      feature_views.emplace_back(feature);
    }
    const std::string_view manifest_bytes =
        ctx.sources.bytes(manifest_file).value_or(std::string_view{});
    const std::string_view target_name =
        manifest.bins[0].name.empty() ? manifest.name : manifest.bins[0].name;
    const base::Digest128 key = cache_key(CacheInputs{
        .files = files,
        .width = ctx.target.width,
        .compiler_version = ctx.version,
        .manifest = manifest_bytes,
        .triple = ctx.target.triple,
        .target_name = target_name,
        .is_lib = false,
        .emit_entry = mode == EmitMode::Executable,
        .testing = ctx.testing,
        .freestanding = ctx.freestanding,
        .features = feature_views,
        .summary_digests = ctx.summary_digests,
    });
    // The entry lives in the shared `out/.cache`: the directory the
    // lowering stores into is the one this lookup asks, so a hit here and
    // a hit there are the same entry.
    const path::Path cache_root = cache_dir.join(".cache");
    std::optional<lowering::LoweredPackage> cached =
        cache_load(ctx, cache_entry_path(cache_root.as_view(), key), identity);
    if (cached.has_value()) {
      ctx.cache_outcome =
          combine_cache_outcome(ctx.cache_outcome, CacheOutcome::Hit);
      CachedFrontBuild front;
      front.package =
          std::make_unique<lowering::LoweredPackage>(std::move(*cached));
      front.front =
          FrontCache{std::string(cache_root.as_view()), key, identity};
      *cached_out = std::move(front);
      return base::make_ok(std::move(sources));
    }
    ctx.cache_outcome =
        combine_cache_outcome(ctx.cache_outcome, CacheOutcome::Miss);
  }
  // The module-input naming is artifact-relative; the only work `resolve`
  // does not repeat between a binary and a library is this, so its own
  // scope shows what repeating it costs.
  PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(ctx.profiler, "resolve-target",
                                           "frontend");
  // Parsing admits the closure's files and the staged prelude, and
  // the prelude's ids follow the loaded files', so the order is the
  // one discovery loaded in.
  base::Result<ParsedFiles, diag::Reported> parse_result =
      parse_files(ctx, sources.closure_ids);
  if (parse_result.is_err() || (ctx.bag.has_errors() && !tolerate_errors)) {
    return base::make_err(diag::Reported{});
  }
  sources.parsed = std::move(parse_result).unwrap();
  sources.prelude.reserve(prelude.size());
  for (const analyzer::ModuleInput& input : prelude) {
    sources.prelude.push_back(parsed_module(sources.parsed, input));
  }
  base::Result<std::vector<analyzer::ModuleInput>, diag::Reported>
      selection_inputs = [&] {
        PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(ctx.profiler, "select",
                                                 "frontend");
        return select_modules(ctx, manifest, root, found.files);
      }();
  if (selection_inputs.is_err() || (ctx.bag.has_errors() && !tolerate_errors)) {
    return base::make_err(diag::Reported{});
  }
  sources.selection = std::move(selection_inputs).unwrap();
  // A member under test brings its own modules into the staged tree: the
  // run then checks it where every other package reaches it, which is the
  // only place its dialect holds - declarations of builtin types,
  // implementations of the specs its project seals, and the facade that
  // offers its surface without a `use`. The name is the one the embedded
  // copy has, so a `use` path spells the member either way, and the
  // facade keeps the role the embedded path gives it.
  if (!member.empty()) {
    sources.staged_member.reserve(sources.selection.size());
    for (const analyzer::ModuleInput& input : sources.selection) {
      std::string path(member);
      path += '/';
      path += input.name;
      sources.staged_member.push_back(analyzer::ModuleInput{
          pkg::copy_str(ctx.arena, path), input.id, input.name == "prelude"});
    }
  }

  // A dependency's modules pair with the files they came from the
  // way the package's own do, and the identity the resolver stages
  // them behind is the arena-copied name the clash checks above
  // already hold.
  for (const LoadedDependency& dependency : dependencies) {
    // A package a summary answers for spells its surface once, after the
    // tree's own sources were parsed, and each of its modules takes the
    // items the surface holds for it.
    std::optional<analyzer::SummarySurface> surface;
    if (dependency.artifact.has_value()) {
      surface = analyzer::spell_summary_surface(
          *dependency.artifact, package_identity(dependency.manifest.name),
          ctx.ast, ctx.strings);
    }
    for (const analyzer::ModuleInput& input : dependency.modules) {
      if (input.id != source::UNKNOWN_FILE) {
        sources.dependency_modules.push_back(
            parsed_module(sources.parsed, input));
        continue;
      }
      std::span<const ast::ItemIdx> items;
      std::span<const analyzer::SummarySymbol> symbols;
      std::span<const std::string_view> generic_names;
      if (surface.has_value()) {
        for (const analyzer::SummarySurface::Module& module :
             surface->modules) {
          if (analyzer::summary_module_name(module.path) == input.name) {
            items = module.items;
            symbols = module.symbols;
            if (!module.generic_names.empty()) {
              // The names are views of the name table, which outlives
              // the resolution; the list that holds them is this run's.
              sources.summary_generic_names.push_back(module.generic_names);
              generic_names = sources.summary_generic_names.back();
            }
            break;
          }
        }
      }
      // The resolver reads no path for a dependency's modules, so an
      // empty one stands for the module a summary spelled.
      analyzer::ModuleInput spelled = input;
      spelled.summary_symbols = symbols;
      spelled.summary_generic_names = generic_names;
      if (dependency.artifact.has_value()) {
        // The artifact lives in the run's dependency table, so the
        // tree may borrow its storage and interner.
        // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
        const ir::LoadedIr& artifact = *dependency.artifact;
        spelled.summary_storage = &*artifact.storage;
        spelled.summary_strings = artifact.strings.get();
        spelled.summary_needs_drop = artifact.needs_drop;
        spelled.summary_not_movable = artifact.not_movable;
      }
      sources.dependency_modules.push_back(analyzer::ParsedModule{
          spelled, path::Path::from_native(std::string_view{}).unwrap(),
          items});
    }
  }
  // The spans hold into `dependency_modules`, which holds every
  // module by now, so the views stay valid for every artifact.
  sources.dependencies.reserve(dependencies.size());
  usize begin = 0;
  for (usize i = 0; i < dependencies.size(); ++i) {
    const LoadedDependency& dependency = dependencies[i];
    const usize end = begin + dependency.modules.size();
    sources.dependencies.push_back(analyzer::DependencyPackage{
        identities[i], dependency.head,
        std::span<const std::string_view>(
            dependency.manifest.modules.exports,
            dependency.manifest.modules.export_count),
        std::span<const analyzer::ParsedModule>(
            sources.dependency_modules.data() + begin, end - begin),
        dependency.object});
    begin = end;
  }
  // The root's policy names the package itself and no project; a sealed
  // spec it declares is implementable only from inside it. A package
  // staged as an embedded member is the exception: it carries the
  // embedded project's identity, because that is the identity its tree was
  // staged with and the one its own sealed specs are implemented under.
  // The member is in the project's namespace too: `std::fmt` reaches the
  // member's own root the way a dependent's `use` would.
  sources.policies.push_back(analyzer::PackagePolicy{
      manifest.name, member.empty() ? std::string_view{} : STD_SUITE_IDENTITY,
      member.empty() ? std::string_view{} : STD_PROJECT_IDENTITY,
      std::span<const std::string_view>(manifest.project_only,
                                        manifest.project_only_count),
      std::span<const std::string_view>(manifest.implement,
                                        manifest.implement_count)});
  for (usize i = 0; i < dependencies.size(); ++i) {
    const pkg::PackageManifest& dependency = dependencies[i].manifest;
    sources.policies.push_back(analyzer::PackagePolicy{
        identities[i], dependencies[i].project, dependencies[i].head,
        std::span<const std::string_view>(dependency.project_only,
                                          dependency.project_only_count),
        std::span<const std::string_view>(dependency.implement,
                                          dependency.implement_count)});
  }
  // Every selected staged member has the one embedded project's identity,
  // so a member's implementation may reach a spec another member seals.
  for (const analyzer::PackagePolicy& policy :
       std_package_policies(selection)) {
    sources.policies.push_back(policy);
  }
  return base::make_ok(std::move(sources));
}

// Resolves one target, binary or library, into its module tree, from a
// package whose files have already been parsed. The root file becomes the
// nameless entry module; the remaining selected modules resolve around it
// exactly as for a binary. Parsing does not depend on the target, so the
// only work here is naming: which file is the entry, and which directory
// the other names are read relative to.
base::Result<Artifact, diag::Reported> resolve_target(
    PipelineContext& ctx,
    const path::Path& root,
    const pkg::PackageManifest& manifest,
    const PackageSources& sources,
    std::string_view target_path,
    std::string_view target_name,
    ArtifactKind kind,
    const std::optional<diag::Origin>& target_origin,
    std::string_view member,
    analyzer::ModuleTree* recovered_out) {
  const path::Path target_file_path = root.join(target_path);
  source::FileId root_file = source::UNKNOWN_FILE;
  for (const ParsedFile& file : sources.parsed.files) {
    if (file.path == target_file_path) {
      root_file = file.id;
      break;
    }
  }
  // The two rejections below name the kind of target that failed, so a
  // library and a binary in one package are told apart.
  if (root_file == source::UNKNOWN_FILE) {
    if (kind == ArtifactKind::Lib) {
      (void)emit_artifact<i18n::Key::PipelineLibArtifactNotDiscovered>(
          ctx.bag, target_origin, std::nullopt, {}, DiagCode::NoTargets,
          target_path);
    } else {
      (void)emit_artifact<i18n::Key::PipelineBinArtifactNotDiscovered>(
          ctx.bag, target_origin, std::nullopt, {}, DiagCode::NoTargets,
          target_path);
    }
    return base::make_err(diag::Reported{});
  }

  // A member of the embedded project being compiled from its own sources
  // is the toolchain's copy of it: the tree is the member staged under
  // its project path, exactly as the test runner stages it, so the facade
  // and the sealed specs are the ones the sources were written against.
  // The modules hang below that staged root and the entry file is where
  // the staged tree roots, so the staged copy is the only copy in the
  // tree.
  const bool staged_member = !member.empty();
  // Under a staged member the tree roots at the member's fileless anchor,
  // not at any one of the staged files; build_tree marks the anchor's
  // module as the root through the staging pass.
  source::FileId tree_root = source::UNKNOWN_FILE;
  bool root_selected = false;
  std::vector<analyzer::ModuleInput> inputs;
  // The name each file has claimed. A name is compared against the one
  // already claimed rather than against every input so far.
  std::unordered_map<std::string_view, source::FileId> claimed;
  // Module paths resolve relative to the target root's directory.
  std::string_view input;
  {
    const usize slash = target_path.rfind('/');
    if (slash != std::string_view::npos) {
      input = target_path.substr(0, slash);
    }
  }
  for (const analyzer::ModuleInput& entry : sources.selection) {
    if (entry.id == root_file) {
      root_selected = true;
      if (!staged_member) {
        inputs.push_back({"", entry.id});
      }
      continue;
    }
    if (staged_member) {
      continue;
    }
    std::string_view name = entry.name;
    if (!input.empty() && name.size() > input.size() &&
        name.substr(0, input.size()) == input && name[input.size()] == '/') {
      name.remove_prefix(input.size() + 1);
    }
    // Stripping the target's directory can map two distinct files onto
    // one module name; the resolver would report that as a duplicate,
    // which is true but hides which file collided. Name the pair here.
    const auto prior = claimed.find(name);
    if (prior != claimed.end() && prior->second != entry.id) {
      (void)emit_artifact<i18n::Key::PipelineModuleSharedByTwoFiles>(
          ctx.bag, target_origin, std::nullopt, {}, DiagCode::NoTargets, name,
          input);
      return base::make_err(diag::Reported{});
    }
    claimed.emplace(name, entry.id);
    inputs.push_back({name, entry.id, entry.is_facade});
  }
  if (!root_selected) {
    if (kind == ArtifactKind::Lib) {
      (void)emit_artifact<i18n::Key::PipelineLibArtifactNotSelected>(
          ctx.bag, target_origin, std::nullopt, {}, DiagCode::NoTargets,
          target_path);
    } else {
      (void)emit_artifact<i18n::Key::PipelineBinArtifactNotSelected>(
          ctx.bag, target_origin, std::nullopt, {}, DiagCode::NoTargets,
          target_path);
    }
    return base::make_err(diag::Reported{});
  }

  std::vector<analyzer::ParsedModule> modules;
  modules.reserve(inputs.size());
  for (const analyzer::ModuleInput& input : inputs) {
    modules.push_back(parsed_module(sources.parsed, input));
  }
  std::vector<analyzer::ParsedModule> prelude(sources.prelude.begin(),
                                              sources.prelude.end());
  if (staged_member) {
    // The staged modules hang below a fileless member root, and the
    // tree's root is a file: an empty virtual one standing in for the
    // member's root, so `package::` and `use std::fmt::display::Display`
    // spell the member the way its sources do.
    const source::FileId anchor = ctx.sources.add_virtual(
        std::string(member) + std::string(path::SOURCE_EXTENSION),
        std::string_view{});
    const std::span<const source::FileId> ids{&anchor, 1};
    base::Result<ParsedFiles, diag::Reported> parsed = parse_files(ctx, ids);
    if (parsed.is_ok()) {
      ParsedFiles anchor_parsed = std::move(parsed).unwrap();
      prelude.insert(prelude.begin(),
                     parsed_module(anchor_parsed,
                                   analyzer::ModuleInput{member, anchor,
                                                         /*is_facade=*/false}));
      tree_root = anchor;
    } else {
      return base::make_err(diag::Reported{});
    }
    for (const analyzer::ModuleInput& input : sources.staged_member) {
      prelude.push_back(parsed_module(sources.parsed, input));
    }
  }
  base::Result<analyzer::ModuleTree, diag::Reported> tree = [&] {
    PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(ctx.profiler, "resolve-tree",
                                             "frontend");
    return analyzer::resolve_modules(
        staged_member ? tree_root : root_file, modules, manifest.name, ctx.ast,
        ctx.bag, prelude, std_hints(), sources.dependencies, sources.policies,
        ctx.profiler, recovered_out);
  }();
  if (tree.is_err() || ctx.bag.has_errors()) {
    if (tree.is_ok() && recovered_out != nullptr) {
      *recovered_out = std::move(tree).unwrap();
    }
    return base::make_err(diag::Reported{});
  }
  Artifact target;
  target.tree = std::move(tree).unwrap();
  target.file_count = sources.file_count;
  target.closure_ids = sources.closure_ids;
  // A dependency a summary answered for contributes its own object to
  // the link.
  for (const analyzer::DependencyPackage& dependency : sources.dependencies) {
    if (!dependency.object.empty()) {
      target.linked_objects.emplace_back(dependency.object);
    }
  }
  // A target that names nothing is the package, which is what makes a
  // one-file manifest readable.
  target.name = target_name.empty() ? manifest.name : target_name;
  target.kind = kind;
  return base::make_ok(target);
}

// The package a command works on: its manifest with the keys it takes
// from the project it sits in, and whether that project lists it.
struct LoadedPackage {
  pkg::PackageManifest manifest;
  std::optional<EnclosingProject> project;
  bool member = false;
};

// Parses the manifest the caller probed and merges the project it sits in.
// Every command that reads a package starts here: a package's license, its
// version, and its spec seals all come from the same walk.
void resolve_features(PipelineContext& ctx,
                      const pkg::PackageManifest& manifest);

base::Result<LoadedPackage, diag::Reported> load_package(
    PipelineContext& ctx,
    const path::Path& root,
    source::FileId manifest_file,
    std::string_view manifest_name) {
  // Entry validation: the caller supplies a raw manifest id, which must
  // name a loaded file, and the bytes must then be structurally whole
  // before any field is read.
  const std::optional<std::string_view> manifest_bytes =
      ctx.sources.bytes(manifest_file);
  if (!manifest_bytes.has_value()) {
    const u32 index = ctx.bag.emit<i18n::Key::PipelineManifestNotLoaded>(
        DiagCode::IoError, manifest_name);
    (void)index;
    return base::make_err(diag::Reported{});
  }
  base::Result<pkg::PackageManifest, diag::Reported> parsed =
      pkg::parse_manifest(*manifest_bytes, manifest_name, manifest_file,
                          ctx.bag, ctx.arena);
  if (parsed.is_err()) {
    return base::make_err(diag::Reported{});
  }
  LoadedPackage loaded;
  loaded.manifest = std::move(parsed).unwrap();
  resolve_features(ctx, loaded.manifest);
  // A package that sits inside a project takes the keys it spelled from
  // it; one that is not listed is standalone, and a marker with no
  // project to resolve against is an error rather than a silent {0,0,0}.
  loaded.project = find_enclosing_project(ctx, root);
  if (!loaded.project.has_value() && ctx.bag.has_errors()) {
    return base::make_err(diag::Reported{});
  }
  loaded.member =
      loaded.project.has_value() &&
      project_lists_member(loaded.project->manifest, loaded.project->member);
  if (loaded.member) {
    base::Result<void, pkg::InheritError> inherited =
        pkg::inherit_from_project(loaded.manifest, loaded.project->manifest);
    if (inherited.is_err()) {
      pkg::report_inherit_error(std::move(inherited).unwrap_err(),
                                loaded.manifest, loaded.project->manifest,
                                manifest_name, ctx.bag);
      return base::make_err(diag::Reported{});
    }
  } else if (loaded.manifest.version_from_project ||
             loaded.manifest.owner_from_project ||
             loaded.manifest.license_from_project) {
    std::optional<diag::Origin> marker;
    if (loaded.manifest.version_from_project) {
      marker = loaded.manifest.version_origin;
    } else if (loaded.manifest.owner_from_project) {
      marker = loaded.manifest.owner_origin;
    } else {
      marker = loaded.manifest.license_origin;
    }
    if (!marker.has_value()) {
      marker = loaded.manifest.document;
    }
    (void)emit_artifact<i18n::Key::PipelineInheritsWithoutProject>(
        ctx.bag, marker, std::nullopt, {}, DiagCode::NoManifest, manifest_name);
    return base::make_err(diag::Reported{});
  }
  base::Result<void, pkg::ManifestError> verified =
      pkg::verify_manifest(loaded.manifest);
  if (verified.is_err()) {
    pkg::report_manifest_error(std::move(verified).unwrap_err(), manifest_name,
                               ctx.bag);
    return base::make_err(diag::Reported{});
  }
  return base::make_ok(std::move(loaded));
}

// The embedded-project member a package's directory is a copy of, or empty
// when it is not one: the directory sits in a project named for the
// embedded one, that project lists it, and the embedded library ships a
// member of that name. Seals aside, the member the package stands for is
// found by those names, which is what lets the compiler read the
// package's own sources with the member's staged spelling in scope; the
// sources name themselves by it (`use std::fmt::display::Display` inside fmt),
// so the tree stages the package under its member path exactly as the
// sealed members are staged.
std::string_view embedded_member_any(const LoadedPackage& package) {
  if (!package.member || !package.project.has_value()) {
    return {};
  }
  if (project_spelling(package.project->manifest) != STD_SUITE_IDENTITY) {
    return {};
  }
  return package.manifest.name;
}

std::string_view embedded_member_of(const LoadedPackage& package) {
  if (!package.member || !package.project.has_value()) {
    return {};
  }
  if (project_spelling(package.project->manifest) != STD_SUITE_IDENTITY) {
    return {};
  }
  const std::string_view name = package.manifest.name;
  if (std_seals_for(name) == nullptr) {
    return {};
  }
  return name;
}

// Resolves the CPU features this run declares: the manifest's [target]
// features with the command line's `--feature` applied over them (a
// `-` prefix removes). Names the toolchain does not spell are refused
// here, where an origin exists to name; the gate's own unknown-value
// diagnostic covers the spellings inside `#[when]`. A feature whose
// arch is not the build's own is refused the same way: a promise the
// code for this target cannot keep is an error, not a silent ignore.
void resolve_features(PipelineContext& ctx,
                      const pkg::PackageManifest& manifest) {
  ctx.features.clear();
  for (u32 i = 0; i < manifest.feature_count; ++i) {
    ctx.features.emplace_back(manifest.features[i]);
  }
  for (const std::string& named : ctx.feature_list) {
    if (!named.empty() && named.front() == '-') {
      const std::string_view removed(named.begin() + 1, named.end());
      std::erase(ctx.features, removed);
      continue;
    }
    if (std::find(ctx.features.begin(), ctx.features.end(), named) ==
        ctx.features.end()) {
      ctx.features.push_back(named);
    }
  }
  std::vector<std::string> kept;
  kept.reserve(ctx.features.size());
  for (const std::string& named : ctx.features) {
    const target::Feature* feature = target::find_feature(named);
    if (feature == nullptr) {
      std::vector<std::string_view> spellings;
      for (const target::Feature& entry : target::KNOWN_FEATURES) {
        spellings.push_back(entry.name);
      }
      std::string known;
      for (const std::string_view spelling : spellings) {
        if (!known.empty()) {
          known += ", ";
        }
        known += spelling;
      }
      const u32 index = ctx.bag.emit<i18n::Key::PipelineUnknownFeature>(
          DiagCode::UnknownFeature, diag::Span{}, std::string_view(named),
          known);
      (void)index;
      continue;
    }
    const std::string_view arch = codegen::arch_of(ctx.target.triple);
    if (feature->arch != arch) {
      const u32 index = ctx.bag.emit<i18n::Key::PipelineFeatureWrongArch>(
          DiagCode::UnknownFeature, diag::Span{}, std::string_view(named),
          feature->arch, arch);
      (void)index;
      continue;
    }
    kept.push_back(named);
  }
  ctx.features = std::move(kept);
}

}  // namespace

base::Result<std::vector<Artifact>, diag::Reported> resolve_artifacts(
    PipelineContext& ctx,
    const path::Path& root,
    source::FileId manifest_file,
    std::string_view manifest_name,
    ArtifactScope scope,
    std::string* package_name_out,
    EmitMode mode,
    std::optional<CachedFrontBuild>* cached_out,
    std::vector<Artifact>* recovered_out) {
  PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(ctx.profiler, "targets", "frontend");
  base::Result<LoadedPackage, diag::Reported> loaded =
      load_package(ctx, root, manifest_file, manifest_name);
  if (loaded.is_err()) {
    return base::make_err(diag::Reported{});
  }
  LoadedPackage package = std::move(loaded).unwrap();
  if (package_name_out != nullptr) {
    *package_name_out = std::string(package.manifest.name);
  }
  if (package.manifest.bin_count == 0 && package.manifest.lib == nullptr) {
    (void)emit_artifact<i18n::Key::PipelineManifestNoTarget>(
        ctx.bag, package.manifest.document, std::nullopt, {},
        DiagCode::NoTargets, manifest_name);
    return base::make_err(diag::Reported{});
  }
  if (package.manifest.bin_count > 1) {
    (void)emit_artifact<i18n::Key::PipelineManifestTooManyBinArtifacts>(
        ctx.bag, package.manifest.bins[1].origin,
        package.manifest.bins[0].origin,
        i18n::text<i18n::Key::PipelineFirstDeclaredHere>(ctx.bag.language()),
        DiagCode::NoTargets, manifest_name, package.manifest.bin_count);
    return base::make_err(diag::Reported{});
  }
  // A member of the embedded project being compiled from its source tree
  // (the standard library checking itself) stages its own files the way
  // the test runner does, so its facade is the one its own code was
  // written against. Otherwise the member's unqualified names resolve
  // against the embedded copy of some other member and not this one.
  const std::string_view member = embedded_member_any(package);
  // Artifacts land under the target's own directory, so one `out/` holds
  // every target side by side: the package's `out/<triple>/`, or the
  // member's directory under the project's. The cache entries stay in the
  // shared `out/.cache` - their keys name the triple - and every reader
  // and writer of an entry names that directory, the fast path below as
  // much as the lowering's store.
  const path::Path cache_dir =
      package.project.has_value() && package.member
          ? package.project->root.join(path::DEFAULT_OUT_DIR)
          : root.join(path::DEFAULT_OUT_DIR);
  path::Path artifact_dir = cache_dir.join(ctx.target.triple);
  if (package.project.has_value() && package.member) {
    artifact_dir = artifact_dir.join(package.project->member);
  }
  base::Result<PackageSources, diag::Reported> sources =
      collect_package_sources(
          ctx, root, package.manifest, member, mode, manifest_file, cache_dir,
          package.project.has_value() ? &*package.project : nullptr, cached_out,
          recovered_out != nullptr);
  if (sources.is_err() || (ctx.bag.has_errors() && recovered_out == nullptr)) {
    return base::make_err(diag::Reported{});
  }
  const PackageSources collected = std::move(sources).unwrap();

  // The cache answered before the frontend ran: the single binary
  // target stands on the loaded reading, with a tree nothing reads -
  // the frontend the tree feeds is what the entry replaced.
  if (cached_out != nullptr && cached_out->has_value()) {
    std::vector<Artifact> targets;
    Artifact target;
    target.file_count = collected.file_count;
    target.closure_ids = collected.closure_ids;
    for (const analyzer::DependencyPackage& dependency :
         collected.dependencies) {
      if (!dependency.object.empty()) {
        target.linked_objects.emplace_back(dependency.object);
      }
    }
    target.name = package.manifest.bins[0].name.empty()
                      ? package.manifest.name
                      : package.manifest.bins[0].name;
    target.kind = ArtifactKind::Bin;
    targets.push_back(std::move(target));
    for (Artifact& artifact : targets) {
      artifact.output_dir = artifact_dir;
      artifact.cache_dir = cache_dir;
    }
    if (package_name_out != nullptr) {
      *package_name_out = std::string(package.manifest.name);
    }
    return base::make_ok(std::move(targets));
  }

  std::vector<Artifact> targets;
  // The binary comes first: `alcy run` takes the front artifact, and a
  // package's headline artifact is its executable.
  const auto add = [&](std::string_view path, std::string_view name,
                       ArtifactKind kind,
                       const std::optional<diag::Origin>& target_origin)
      -> base::Result<void, diag::Reported> {
    analyzer::ModuleTree recovered_tree;
    base::Result<Artifact, diag::Reported> target =
        resolve_target(ctx, root, package.manifest, collected, path, name, kind,
                       target_origin, member, &recovered_tree);
    if (target.is_err() || ctx.bag.has_errors()) {
      if (recovered_out == nullptr || recovered_tree.modules.empty()) {
        return base::make_err(diag::Reported{});
      }
      Artifact partial;
      partial.tree = recovered_tree;
      partial.file_count = collected.file_count;
      partial.closure_ids = collected.closure_ids;
      partial.name = name.empty() ? package.manifest.name : name;
      partial.kind = kind;
      recovered_out->push_back(std::move(partial));
      return base::make_ok();
    }
    targets.push_back(std::move(target).unwrap());
    return base::make_ok();
  };
  if (package.manifest.bin_count == 1) {
    base::Result<void, diag::Reported> added =
        add(package.manifest.bins[0].path, package.manifest.bins[0].name,
            ArtifactKind::Bin, package.manifest.bins[0].origin);
    if (added.is_err()) {
      return base::make_err(diag::Reported{});
    }
  }
  if (scope == ArtifactScope::All && package.manifest.lib != nullptr) {
    base::Result<void, diag::Reported> added =
        add(package.manifest.lib->path, package.manifest.lib->name,
            ArtifactKind::Lib, package.manifest.lib->origin);
    if (added.is_err()) {
      return base::make_err(diag::Reported{});
    }
  }
  // A member's artifacts belong to the project: one out/ for the whole
  // project, one directory per member.
  for (Artifact& target : targets) {
    target.output_dir = artifact_dir;
    target.cache_dir = cache_dir;
  }
  return base::make_ok(targets);
}

namespace {

// A target's path names the module a build enters through: `main.al` is
// the module `main`, and `text/run.al` is `text/run`.
std::string_view module_of(std::string_view target_path) {
  if (target_path.ends_with(path::SOURCE_EXTENSION)) {
    target_path.remove_suffix(path::SOURCE_EXTENSION.size());
  }
  return target_path;
}

}  // namespace

base::Result<TestPackage, diag::Reported> resolve_test_package(
    PipelineContext& ctx,
    const path::Path& root,
    source::FileId manifest_file,
    std::string_view manifest_name,
    testgen::Execution execution,
    const BuildProgressObserver* progress) {
  PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(ctx.profiler, "tests", "frontend");
  base::Result<LoadedPackage, diag::Reported> loaded =
      load_package(ctx, root, manifest_file, manifest_name);
  if (loaded.is_err()) {
    return base::make_err(diag::Reported{});
  }
  LoadedPackage package = std::move(loaded).unwrap();
  if (progress != nullptr && progress->begin != nullptr) {
    progress->begin(progress->ctx, package.manifest.name, 1, false);
  }
  // A package whose directory is a copy of an embedded member is tested as
  // that member: the run stages the package's own files in the member's
  // tree, so the sealed specs and builtin type declarations its dialect
  // allows are in force exactly where every other package meets them.
  const std::string_view member = embedded_member_of(package);
  // A run needs modules rather than a target: a package that builds no
  // artifact of its own - every member of a project is one - still has
  // tests, so this resolves the selection rather than a target's tree.
  base::Result<PackageSources, diag::Reported> collected =
      collect_package_sources(
          ctx, root, package.manifest, member, EmitMode::Executable,
          source::UNKNOWN_FILE, root.join(path::DEFAULT_OUT_DIR),
          package.project.has_value() ? &*package.project : nullptr,
          /*cached_out=*/nullptr);
  if (collected.is_err() || ctx.bag.has_errors()) {
    return base::make_err(diag::Reported{});
  }
  PackageSources sources = std::move(collected).unwrap();

  // A build enters the tree through the module its target names, and a run
  // enters the same way: a test body then reaches the package's other
  // modules by the names the module's own code already uses, and the
  // driver stands in for that module's entry point instead of beside it. A
  // package that declares no target - every member of a project is one -
  // enters through the driver, and its modules hang below it.
  const analyzer::ModuleInput* entry = nullptr;
  if (member.empty()) {
    std::string_view entry_name;
    if (package.manifest.bin_count > 0) {
      entry_name = module_of(package.manifest.bins[0].path);
    } else if (package.manifest.lib != nullptr) {
      entry_name = module_of(package.manifest.lib->path);
    }
    for (const analyzer::ModuleInput& input : sources.selection) {
      if (!entry_name.empty() && input.name == entry_name) {
        entry = &input;
        break;
      }
    }
  }

  TestPackage result;
  // Splicing replaces a file's items before the modules are paired with
  // their files, so the tree resolves the functions a `#[test] fn` became.
  // A file reached by two module inputs is spliced once, and the second
  // input keeps the items the first wrote.
  std::vector<source::FileId> spliced;
  for (const analyzer::ModuleInput& input : sources.selection) {
    if (std::find(spliced.begin(), spliced.end(), input.id) != spliced.end()) {
      continue;
    }
    const ParsedFile* const file = sources.parsed.find(input.id);
    DCHECK(file != nullptr);
    if (file == nullptr) {
      continue;
    }
    testgen::GatheredModule module =
        testgen::gather_tests(file->items, input.name, ctx.ast);
    sources.parsed.files[sources.parsed.by_id[input.id]].items = module.items;
    spliced.push_back(input.id);
    for (const testgen::RefusedTest& refused : module.refused) {
      switch (refused.reason) {
        case testgen::Refusal::Returns:
          (void)ctx.bag.emit<i18n::Key::PipelineTestReturns>(
              DiagCode::TestReturns, refused.name.span, input.name,
              refused.name.name);
          break;
        case testgen::Refusal::NamedMain:
          (void)ctx.bag.emit<i18n::Key::PipelineTestNamedMain>(
              DiagCode::TestNamedMain, refused.name.span, input.name);
          break;
        case testgen::Refusal::Collides:
          (void)ctx.bag.emit<i18n::Key::PipelineTestCollidesWithItem>(
              DiagCode::TestCollidesWithItem, refused.name.span,
              refused.name.name, input.name);
          break;
        case testgen::Refusal::Duplicates:
          (void)ctx.bag.emit<i18n::Key::PipelineTestDuplicateName>(
              DiagCode::TestDuplicateName, refused.name.span, refused.name.name,
              input.name);
          break;
      }
    }
    for (testgen::TestCase& test : module.tests) {
      test.in_root = entry != nullptr && entry->id == input.id;
      result.tests.push_back(std::move(test));
    }
  }
  // The member's modules join the prelude the tree resolves, and only
  // now: the splice above replaced their items, so this is where the
  // prelude names what the run wrote.
  for (const analyzer::ModuleInput& input : sources.staged_member) {
    sources.prelude.push_back(parsed_module(sources.parsed, input));
  }

  // A package with no tests has nothing for the driver to call: a module
  // the run enters through that declares its own entry point keeps it and
  // the driver joins as an empty module, so the package builds as the
  // program it is - its entry point included, which a run with tests
  // replaces. A package whose entry declares no entry point, and one
  // entered through the driver itself, keep the stand-in: either way the
  // tree a run builds can be entered.
  bool entry_keeps_its_main = false;
  if (entry != nullptr && result.tests.empty()) {
    const ParsedFile* const entry_file = sources.parsed.find(entry->id);
    if (entry_file != nullptr) {
      for (const ast::ItemIdx index : entry_file->items) {
        if (!ctx.ast.items.bound(index)) {
          continue;
        }
        const ast::ItemNode& item = ctx.ast.items[index];
        if (item.kind == ast::ItemKind::Fn &&
            item.payload.get<ast::ItemFn>().name.name == "main") {
          entry_keeps_its_main = true;
          break;
        }
      }
    }
  }
  // The driver is syntax like any other module, so it is parsed through
  // the same path: it is the entry module of the tree the run enters, or
  // the items of that module when the package names one.
  // The driver's imports start at the tree the driver and the package's
  // own modules form, whichever module the tree grew from.
  const std::string driver =
      entry_keeps_its_main ? std::string()
                           : testgen::driver_source(result.tests, execution);
  const source::FileId driver_file =
      ctx.sources.add_virtual(driver_file_name(package.manifest.name), driver);
  base::Result<ParsedFiles, diag::Reported> driver_parsed =
      parse_files(ctx, std::span<const source::FileId>(&driver_file, 1));
  if (driver_parsed.is_err()) {
    return base::make_err(diag::Reported{});
  }
  const ParsedFiles parsed_driver = std::move(driver_parsed).unwrap();
  // A member's tree is the member's: the driver is its root module, so
  // the imports above reach the member's modules below it and the member
  // reaches them the way its own code does.
  const analyzer::ModuleInput driver_input{
      member.empty() ? std::string_view{} : member, driver_file};
  source::FileId tree_root = driver_file;
  if (entry != nullptr) {
    const ParsedFile* const module_file = sources.parsed.find(entry->id);
    const ParsedFile* const driver_items_file = parsed_driver.find(driver_file);
    DCHECK(module_file != nullptr);
    DCHECK(driver_items_file != nullptr);
    if (module_file != nullptr && driver_items_file != nullptr) {
      if (entry_keeps_its_main) {
        // The module builds as the program it is, entry point included;
        // the driver joins nothing, and the tree enters through the
        // module it always does.
        tree_root = entry->id;
      } else {
        // The driver joins the module here, so here is where a name the
        // two share is refused: resolution would find the duplicate and
        // point at the generated module, which names neither the item the
        // reader wrote nor the reason it cannot stay.
        const std::vector<ast::Ident> clashes =
            testgen::driver_collisions(module_file->items, execution, ctx.ast);
        if (!clashes.empty()) {
          for (const ast::Ident& clash : clashes) {
            (void)ctx.bag.emit<i18n::Key::PipelineTestDriverReserved>(
                DiagCode::TestDriverReserved, clash.span, clash.name,
                entry->name);
          }
          return base::make_err(diag::Reported{});
        }
        sources.parsed.files[sources.parsed.by_id[entry->id]].items =
            testgen::entry_items(module_file->items, driver_items_file->items,
                                 ctx.ast);
        tree_root = entry->id;
      }
    }
  }

  // A member's modules are already the staged tree, so the driver joins
  // that tree as its root rather than standing beside it: naming them
  // again would open one module twice.
  std::vector<analyzer::ParsedModule> modules;
  if (member.empty()) {
    modules.reserve(sources.selection.size() + 1);
    if (entry == nullptr) {
      modules.push_back(parsed_module(parsed_driver, driver_input));
    }
    for (const analyzer::ModuleInput& input : sources.selection) {
      modules.push_back(parsed_module(sources.parsed, input));
    }
  } else {
    sources.prelude.insert(sources.prelude.begin(),
                           parsed_module(parsed_driver, driver_input));
  }
  base::Result<analyzer::ModuleTree, diag::Reported> tree = [&] {
    PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(ctx.profiler, "resolve-tree",
                                             "frontend");
    return analyzer::resolve_modules(tree_root, modules, package.manifest.name,
                                     ctx.ast, ctx.bag, sources.prelude,
                                     std_hints(), sources.dependencies,
                                     sources.policies, ctx.profiler);
  }();
  if (tree.is_err() || ctx.bag.has_errors()) {
    return base::make_err(diag::Reported{});
  }
  result.artifact.tree = std::move(tree).unwrap();
  result.artifact.file_count = sources.file_count;
  result.artifact.name = package.manifest.name;
  result.artifact.kind = ArtifactKind::Bin;
  for (const analyzer::DependencyPackage& dependency : sources.dependencies) {
    if (!dependency.object.empty()) {
      result.artifact.linked_objects.emplace_back(dependency.object);
    }
  }
  return base::make_ok(std::move(result));
}

base::Result<path::Path, diag::Reported> manifest_directory(
    PipelineContext& ctx,
    std::string_view raw) {
  // A named directory stands as given; the manifest probe reports what
  // is missing about it.
  if (!raw.empty()) {
    base::Result<path::Path, path::PathError> named =
        path::Path::from_native(raw);
    if (named.is_err()) {
      const u32 index = ctx.bag.emit<i18n::Key::PipelineInvalidTarget>(
          DiagCode::IoError, raw);
      (void)index;
      return base::make_err(diag::Reported{});
    }
    return base::make_ok(std::move(named).unwrap());
  }
  // Nothing named: the nearest manifest at or above the working
  // directory is the one the run acts on. A manifest that exists but
  // cannot be read stops the walk, since stepping over it would
  // silently build another tree than the one the user is sitting in.
  base::Result<path::Path, path::PathError> here =
      path::Path::from_native(project_current_dir_path());
  if (here.is_err()) {
    const u32 index =
        ctx.bag.emit<i18n::Key::PipelineNoManifestInCurrentDirectory>(
            DiagCode::NoManifest);
    (void)index;
    return base::make_err(diag::Reported{});
  }
  path::Path at = std::move(here).unwrap();
  while (true) {
    const path::Path candidate = at.join(pkg::MANIFEST_FILE_NAME);
    base::Result<source::FileId, source::SourceError> file =
        ctx.sources.load(candidate.as_view());
    if (file.is_ok()) {
      return base::make_ok(std::move(at));
    }
    if (std::move(file).unwrap_err() != source::SourceError::NotFound) {
      const u32 index = ctx.bag.emit<i18n::Key::PipelineCannotRead>(
          DiagCode::IoError, candidate.as_view());
      (void)index;
      return base::make_err(diag::Reported{});
    }
    const path::Path parent = at.parent();
    if (parent == at) {
      break;
    }
    at = parent;
  }
  const u32 index =
      ctx.bag.emit<i18n::Key::PipelineNoManifestInCurrentDirectory>(
          DiagCode::NoManifest);
  (void)index;
  return base::make_err(diag::Reported{});
}

base::Result<pkg::Toolchain, diag::Reported> load_toolchain(
    PipelineContext& ctx,
    const path::Path& root) {
  PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(ctx.profiler, "toolchain",
                                           "frontend");
  // The toolchain file is small, so the probe, load, and parse are one
  // request, with the load the only file access of the three.
  base::Result<std::optional<source::FileId>, diag::Reported> found =
      load_config_file(ctx, root, pkg::TOOLCHAIN_FILE_NAME);
  if (found.is_err()) {
    return base::make_err(diag::Reported{});
  }
  std::optional<source::FileId> file = std::move(found).unwrap();
  if (!file.has_value()) {
    return base::make_ok(pkg::Toolchain{});
  }
  const source::FileId loaded = *file;
  const path::Path path =
      root.join(pkg::CONFIG_DIR_NAME).join(pkg::TOOLCHAIN_FILE_NAME);
  ctx.plan_files.push_back(loaded);
  const std::optional<std::string_view> bytes = ctx.sources.bytes(loaded);
  if (!bytes.has_value()) {
    (void)emit_artifact<i18n::Key::PkgToolchainNotLoaded>(
        ctx.bag, diag::file_origin(loaded), std::nullopt, {}, DiagCode::IoError,
        path.as_view());
    return base::make_err(diag::Reported{});
  }
  return pkg::parse_toolchain(*bytes, path.as_view(), loaded, ctx.bag,
                              ctx.arena);
}

}  // namespace pipeline
