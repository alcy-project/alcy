// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pipeline/dependencies.h"

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "analyzer/resolve.h"
#include "analyzer/summary.h"
#include "base/hash.h"
#include "diag/bag.h"
#include "diag/origin.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/debug/profiler/profile_scope.h"
#include "fpag/io/io_util.h"
#include "i18n/messages.h"
#include "ir/deserialize.h"
#include "ir/summary.h"
#include "ir/write_input.h"
#include "path/path.h"
#include "pipeline/artifact.h"
#include "pipeline/diag_code.h"
#include "pipeline/modules.h"
#include "pipeline/pipeline.h"
#include "pipeline/pipeline_context.h"
#include "pkg/arena_copy.h"
#include "pkg/manifest.h"
#include "source/source.h"

namespace pipeline {

namespace {

struct ManifestBytes {
  source::FileId file = source::UNKNOWN_FILE;
  std::string_view bytes;
};

template <i18n::Key K, typename... Args>
u32 emit_dep(diag::DiagBag& bag,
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

// Loads the manifest bytes at `manifest_path`. The file stays
// loaded in the source manager, so syntax errors carry a span.
base::Result<ManifestBytes, diag::Reported> load_manifest_bytes(
    PipelineContext& ctx,
    const path::Path& dir,
    const path::Path& manifest_path) {
  // The directory is the first fact: a `path` that names nothing has no
  // manifest question to answer.
  if (!io::is_dir(std::string(dir.as_view()))) {
    const u32 index = ctx.bag.emit<i18n::Key::PipelineNoSuchDirectory>(
        DiagCode::NoSuchDirectory, dir.as_view());
    (void)index;
    return base::make_err(diag::Reported{});
  }
  base::Result<source::FileId, source::SourceError> file =
      ctx.sources.load(manifest_path.as_view());
  if (file.is_err()) {
    // A manifest that cannot be opened is a different refusal from one
    // that is not there.
    if (std::move(file).unwrap_err() != source::SourceError::NotFound) {
      const u32 index = ctx.bag.emit<i18n::Key::PipelineCannotReadManifest>(
          DiagCode::CannotReadManifest, manifest_path.as_view());
      (void)index;
      return base::make_err(diag::Reported{});
    }
    const u32 index = ctx.bag.emit<i18n::Key::PipelineNoManifest>(
        DiagCode::NoManifest, dir.as_view());
    (void)index;
    return base::make_err(diag::Reported{});
  }
  const source::FileId loaded = std::move(file).unwrap();
  const std::optional<std::string_view> bytes = ctx.sources.bytes(loaded);
  if (!bytes.has_value()) {
    const u32 index = ctx.bag.emit<i18n::Key::PipelineManifestNotLoaded>(
        DiagCode::IoError, manifest_path.as_view());
    (void)index;
    return base::make_err(diag::Reported{});
  }
  return base::make_ok(ManifestBytes{loaded, *bytes});
}

// Whether the name is one module path segment, which is what
// the package root a `use` spells has to be: a name holding
// a separator would stage its modules behind a root of its
// own making rather than the package's.
bool is_module_segment(std::string_view name) {
  return name.find('/') == std::string_view::npos &&
         name.find("::") == std::string_view::npos;
}

// Reads the manifest of the package at `dir`, which the
// caller has established names a package.
base::Result<pkg::PackageManifest, diag::Reported> read_manifest(
    PipelineContext& ctx,
    const path::Path& dir,
    const path::Path& manifest_path,
    const pkg::ProjectManifest* project) {
  base::Result<ManifestBytes, diag::Reported> loaded_bytes =
      load_manifest_bytes(ctx, dir, manifest_path);
  if (loaded_bytes.is_err()) {
    return base::make_err(diag::Reported{});
  }
  const ManifestBytes manifest_bytes = std::move(loaded_bytes).unwrap();
  base::Result<pkg::PackageManifest, diag::Reported> parsed =
      pkg::parse_manifest(manifest_bytes.bytes, manifest_path.as_view(),
                          manifest_bytes.file, ctx.bag, ctx.arena);
  if (parsed.is_err()) {
    return base::make_err(diag::Reported{});
  }
  pkg::PackageManifest manifest = std::move(parsed).unwrap();
  // A member takes the identity keys it spelled from its project before
  // the verifier sees it.
  if (project != nullptr) {
    base::Result<void, pkg::InheritError> inherited =
        pkg::inherit_from_project(manifest, *project);
    if (inherited.is_err()) {
      pkg::report_inherit_error(std::move(inherited).unwrap_err(), manifest,
                                *project, manifest_path.as_view(), ctx.bag);
      return base::make_err(diag::Reported{});
    }
  }
  base::Result<void, pkg::ManifestError> verified =
      pkg::verify_manifest(manifest);
  if (verified.is_err()) {
    pkg::report_manifest_error(std::move(verified).unwrap_err(),
                               manifest_path.as_view(), ctx.bag);
    return base::make_err(diag::Reported{});
  }
  return base::make_ok(manifest);
}

// Reads the manifest of the project at `dir`, which the caller
// has established names a project.
base::Result<pkg::ProjectManifest, diag::Reported> read_project_manifest(
    PipelineContext& ctx,
    const path::Path& dir,
    const path::Path& manifest_path) {
  base::Result<ManifestBytes, diag::Reported> loaded_bytes =
      load_manifest_bytes(ctx, dir, manifest_path);
  if (loaded_bytes.is_err()) {
    return base::make_err(diag::Reported{});
  }
  const ManifestBytes manifest_bytes = std::move(loaded_bytes).unwrap();
  base::Result<pkg::ProjectManifest, diag::Reported> parsed =
      pkg::parse_project_manifest(manifest_bytes.bytes, manifest_path.as_view(),
                                  manifest_bytes.file, ctx.bag, ctx.arena);
  if (parsed.is_err()) {
    return base::make_err(diag::Reported{});
  }
  pkg::ProjectManifest manifest = std::move(parsed).unwrap();
  base::Result<void, pkg::ProjectError> verified =
      pkg::verify_project_manifest(manifest);
  if (verified.is_err()) {
    pkg::report_project_error(std::move(verified).unwrap_err(),
                              manifest_path.as_view(), ctx.bag);
    return base::make_err(diag::Reported{});
  }
  return base::make_ok(manifest);
}

namespace {

// Reads the summary a library build leaves beside its object and spells
// its surface, answering false when there is none, when the sources it
// names have outgrown it, or when it carries nothing a dependent can use
// yet.
bool load_summary_dependency(PipelineContext& ctx,
                             const path::Path& dir,
                             const pkg::PackageManifest& manifest,
                             LoadedDependency& out) {
  if (manifest.lib == nullptr) {
    return false;
  }
  // A library with no name of its own answers to the package's.
  const std::string_view lib_name =
      manifest.lib->name.empty() ? manifest.name : manifest.lib->name;
  const std::string file_name = std::string(lib_name) + ".summary";
  // The summary sits beside the artifact, under the target's directory:
  // a dependent building for another triple reads nothing this one wrote.
  const path::Path sidecar =
      dir.join(path::DEFAULT_OUT_DIR).join(ctx.target.triple).join(file_name);
  const std::string sidecar_path(sidecar.as_view());
  if (!io::is_file(sidecar_path)) {
    return false;
  }
  std::string bytes;
  if (!io::try_read_file(sidecar_path, bytes)) {
    return false;
  }
  const std::span<const u8> view(reinterpret_cast<const u8*>(bytes.data()),
                                 bytes.size());
  base::Result<ir::LoadedIr, ir::IrLoadError> loaded = ir::deserialize(view);
  if (loaded.is_err()) {
    return false;
  }
  ir::LoadedIr artifact = std::move(loaded).unwrap();
  // The artifact's identity names every file its own build read: when
  // they are all here, recompute the digest and refuse a summary the
  // sources have outgrown. A package shipped without its sources is
  // answered from the summary alone.
  bool verified = true;
  std::vector<base::Digest128> hashes = artifact.file_hashes;
  for (usize i = 0; i < artifact.file_names.size(); ++i) {
    base::Result<source::FileId, source::SourceError> loaded =
        ctx.sources.load(artifact.file_names[i]);
    if (loaded.is_err()) {
      verified = false;
      break;
    }
    // The digest is the manager's fact about the file, not one this
    // check recomputes from the bytes.
    if (i < hashes.size()) {
      hashes[i] = ctx.sources.digest(std::move(loaded).unwrap());
    }
  }
  if (verified) {
    std::vector<std::string_view> names;
    names.reserve(artifact.file_names.size());
    for (const std::string& name : artifact.file_names) {
      names.push_back(name);
    }
    const ir::FileTable table{.names = names, .hashes = hashes};
    if (ir::identity_digest(table, artifact.width, artifact.compiler_version) !=
        artifact.identity) {
      return false;
    }
  }
  // The dependent's lowering reads this summary, so the bytes that
  // answer for the dependency are part of what its cache entry was
  // built from.
  ctx.summary_digests.push_back(base::hash128(view));
  // The module names the dependent will spell, in row order: the same
  // slash form a `use` writes, without the duplicate separators a
  // dotted path spells.
  out.module_names.clear();
  out.modules.clear();
  for (const ir::SummaryEntry& row : artifact.summary) {
    std::string slash =
        analyzer::summary_module_name(artifact.strings->get(row.path));
    bool seen = false;
    for (const std::string_view name : out.module_names) {
      if (name == slash) {
        seen = true;
        break;
      }
    }
    if (seen) {
      continue;
    }
    // The name outlives the tree: it is copied into the interner the
    // module inputs borrow.
    const std::optional<str::StringPoolId> name_id =
        ctx.strings.intern_name_copied(slash);
    if (!name_id.has_value()) {
      return false;
    }
    out.module_names.push_back(ctx.strings.get(*name_id));
    out.modules.push_back(analyzer::ModuleInput{
        out.module_names.back(), source::UNKNOWN_FILE, false, {}});
  }
  if (out.module_names.empty()) {
    return false;
  }
  out.artifact = std::move(artifact);
  // The object the same build wrote, for the link a build performs; the
  // path is copied into the interner so the target that links it can
  // name it.
  const path::Path object_path = dir.join(path::DEFAULT_OUT_DIR)
                                     .join(ctx.target.triple)
                                     .join(std::string(lib_name) + ".o");
  const std::optional<str::StringPoolId> object_id =
      ctx.strings.intern_copied(object_path.as_view());
  if (object_id.has_value()) {
    out.object = ctx.strings.get(*object_id);
  }
  return true;
}

}  // namespace

// One resolution in flight: the directories on its stack, where a repeat
// is a cycle, and the entries it has reached in traversal order. The
// entries live in the run's table, so two resolutions that share a
// dependency share its entry.
struct Resolution {
  explicit Resolution(StagedDependencies& store) : store(store) {}

  StagedDependencies& store;
  std::vector<path::Path> visited;
  std::vector<const LoadedDependency*> entries;

  void add(const LoadedDependency* entry) {
    for (const LoadedDependency* seen : entries) {
      if (seen == entry) {
        return;
      }
    }
    entries.push_back(entry);
  }
};

bool load_path_edge(PipelineContext& ctx,
                    Resolution& resolution,
                    const path::Path& parent_dir,
                    const pkg::Dependency& dep,
                    const EnclosingProject* enclosing_project,
                    std::vector<const LoadedDependency*>& contributed);

// Loads the package at `dir`, the dependency `spec` names, and every path
// dependency its manifest declares. A directory the run already staged is
// taken from the run's table, subtree and all, so a project's members do not
// read their shared dependencies again; `contributed` collects what this
// edge brought, which is what a later resolution takes on a hit.

bool load_dependency(PipelineContext& ctx,
                     Resolution& resolution,
                     const path::Path& dir,
                     std::string_view spec,
                     std::string_view project,
                     std::string_view head,
                     std::string_view alias,
                     std::string_view expected_name,
                     const pkg::ProjectManifest* project_manifest,
                     const std::optional<diag::Origin>& declaration,
                     std::vector<const LoadedDependency*>& contributed) {
  StagedDependencies& store = resolution.store;
  const std::string key(dir.as_view());
  // A directory the run already staged is taken from the run's table,
  // subtree and all: a project's members do not read their shared
  // dependencies again. The staged entry answers to the project its
  // first edge spelled, and the table is keyed by the directory alone,
  // so an edge that spells another project - a plain path where a project
  // member was staged, or the reverse - would leave one identity
  // answering for two. A directory is one package; the closure names
  // it one way.
  if (const auto found = store.by_dir.find(key); found != store.by_dir.end()) {
    if (found->second.front()->project != project) {
      (void)emit_dep<i18n::Key::PipelineDependencyProjectAmbiguous>(
          ctx.bag, declaration, found->second.front()->declaration,
          i18n::text<i18n::Key::PipelineFirstDeclaredHere>(ctx.bag.language()),
          DiagCode::DependencyProjectMismatch, dir.as_view(),
          found->second.front()->project, project);
      return false;
    }
    for (const LoadedDependency* entry : found->second) {
      resolution.add(entry);
      contributed.push_back(entry);
    }
    return true;
  }
  for (const path::Path& seen : resolution.visited) {
    if (seen == dir) {
      (void)emit_dep<i18n::Key::PipelineDependencyCycle>(
          ctx.bag, declaration, std::nullopt, {}, DiagCode::DependencyCycle,
          dir.as_view());
      return false;
    }
  }
  resolution.visited.push_back(dir);

  const path::Path manifest_path = dir.join(pkg::MANIFEST_FILE_NAME);
  base::Result<pkg::PackageManifest, diag::Reported> read =
      read_manifest(ctx, dir, manifest_path, project_manifest);
  if (read.is_err()) {
    return false;
  }
  const pkg::PackageManifest manifest = std::move(read).unwrap();
  // A dependency is a package, and a package says which files
  // it is: one that declares no target is the error a package
  // without one is, not a package the loader reads anyway.
  if (manifest.bin_count == 0 && manifest.lib == nullptr) {
    (void)emit_dep<i18n::Key::PipelineManifestNoTarget>(
        ctx.bag, manifest.document, declaration, declared_here(ctx.bag),
        DiagCode::NoTargets, manifest.name);
    return false;
  }
  if (!is_module_segment(manifest.name)) {
    (void)emit_dep<i18n::Key::PipelineDependencyBadName>(
        ctx.bag, manifest.name_origin, declaration, declared_here(ctx.bag),
        DiagCode::DependencyBadName, spec, manifest.name);
    return false;
  }
  // A project addresses a member by its package name, so the member's
  // own manifest has to carry that name.
  if (!expected_name.empty() && manifest.name != expected_name) {
    (void)emit_dep<i18n::Key::PipelineDependencyMemberNameMismatch>(
        ctx.bag, manifest.name_origin, declaration, declared_here(ctx.bag),
        DiagCode::DependencyProjectMismatch, spec, manifest.name,
        expected_name);
    return false;
  }

  LoadedDependency dependency;
  dependency.manifest = manifest;
  dependency.declaration = declaration;
  dependency.project = project;
  dependency.head = head;
  dependency.alias = alias;
  // A fresh summary answers for the package's sources; a package the
  // build left one for is not read at all.
  if (!load_summary_dependency(ctx, dir, manifest, dependency)) {
    base::Result<pipeline::DiscoveredSources, diag::Reported> discovered =
        pipeline::discover_sources(dir.as_view(), ctx.sources, ctx.bag);
    if (discovered.is_err()) {
      return false;
    }
    pipeline::DiscoveredSources found = std::move(discovered).unwrap();
    base::Result<std::vector<analyzer::ModuleInput>, diag::Reported> selection =
        select_modules(ctx, manifest, dir, found.files);
    if (selection.is_err() || ctx.bag.has_errors()) {
      return false;
    }
    dependency.modules = std::move(selection).unwrap();
    // The `[lib]` path file is the package root a dependent's `use`
    // spells: its items sit on the fileless root, the way a summary's
    // root module does. Leaving the file named as a child module would
    // make the surface a fresh source read gives differ from the one a
    // stored summary answers with, and the same `use` would resolve or
    // not depending on whether the dependency had been built before.
    if (manifest.lib != nullptr &&
        path::has_source_extension(manifest.lib->path)) {
      const std::string_view lib_module = manifest.lib->path.substr(
          0, manifest.lib->path.size() - path::SOURCE_EXTENSION.size());
      for (analyzer::ModuleInput& input : dependency.modules) {
        if (input.name == lib_module) {
          input.name = {};
          break;
        }
      }
    }
    dependency.files = std::move(found.files);
  }
  // The entry's address is what a closure holds, so the table it lands in
  // never moves its elements.
  store.entries.push_back(std::move(dependency));
  const LoadedDependency* self = &store.entries.back();
  resolution.add(self);
  // What this directory contributes to a closure: itself, and what its own
  // dependencies bring. A project specifier without a source resolves
  // only for the package the run is building - a dependency's own
  // enclosing project is not discovered on this walk, so one naming its
  // siblings stays with the selection layer's report.
  std::vector<const LoadedDependency*> subtree{self};
  for (u32 i = 0; i < manifest.dependency_count; ++i) {
    if (!load_path_edge(ctx, resolution, dir, manifest.dependencies[i], nullptr,
                        subtree)) {
      return false;
    }
  }
  contributed.insert(contributed.end(), subtree.begin(), subtree.end());
  store.by_dir.emplace(key, std::move(subtree));
  resolution.visited.pop_back();
  return true;
}

// Loads the members `dep` selects from the project at `dir`: every
// member the project lists for a glob, or the one member a
// three-segment specifier names. The project's owner and name must
// be the ones the specifier names, and each member loads as a
// package through its own manifest, behind the visited set and the
// staged-dependency table the package loader shares, so cycles and
// shared members behave the same across the project boundary.
bool load_project_members(PipelineContext& ctx,
                          Resolution& resolution,
                          const path::Path& dir,
                          const pkg::Dependency& dep,
                          std::vector<const LoadedDependency*>& contributed) {
  for (const path::Path& seen : resolution.visited) {
    if (seen == dir) {
      (void)emit_dep<i18n::Key::PipelineDependencyCycle>(
          ctx.bag, dep.origin, std::nullopt, {}, DiagCode::DependencyCycle,
          dir.as_view());
      return false;
    }
  }
  // A project root loads no package, so the staged table has no entry under
  // its directory: the manifest is read here, and a run that reaches the
  // project again answers from this one.
  StagedDependencies& store = resolution.store;
  const std::string key(dir.as_view());
  const pkg::ProjectManifest* project = nullptr;
  if (const auto found = store.by_project_dir.find(key);
      found != store.by_project_dir.end()) {
    project = &found->second->manifest;
  } else {
    const path::Path manifest_path = dir.join(pkg::MANIFEST_FILE_NAME);
    base::Result<pkg::ProjectManifest, diag::Reported> read =
        read_project_manifest(ctx, dir, manifest_path);
    if (read.is_err()) {
      return false;
    }
    store.projects.push_back(StagedProject{key, std::move(read).unwrap()});
    const StagedProject* staged = &store.projects.back();
    store.by_project_dir.emplace(staged->dir, staged);
    project = &staged->manifest;
  }
  if (project->owner != dep.owner || project->name != dep.project) {
    (void)emit_dep<i18n::Key::PipelineDependencyProjectMismatch>(
        ctx.bag, dep.origin, project->document, declared_here(ctx.bag),
        DiagCode::DependencyProjectMismatch, dep.spec, dep.owner, dep.project,
        dir.as_view(), project->owner, project->name);
    return false;
  }
  std::vector<std::string_view> members;
  if (dep.project_glob) {
    members.reserve(project->package_count);
    for (u32 i = 0; i < project->package_count; ++i) {
      members.push_back(project->packages[i]);
    }
  } else {
    // The address names the member's package; the path the project
    // lists is found by its last segment.
    std::string_view listed;
    for (u32 i = 0; i < project->package_count; ++i) {
      if (pkg::project_member_name(project->packages[i]) == dep.member) {
        listed = project->packages[i];
        break;
      }
    }
    if (listed.empty()) {
      (void)emit_dep<i18n::Key::PipelineDependencyNotAProjectMember>(
          ctx.bag, dep.origin, project->packages_origin, declared_here(ctx.bag),
          DiagCode::DependencyProjectMismatch, dep.spec, dep.owner,
          dep.project);
      return false;
    }
    members.push_back(listed);
  }
  // The project's closure contains the project: a member resolving
  // back into this directory is a cycle, not a second load.
  resolution.visited.push_back(dir);
  // The project identity each member's policy carries: `owner/name`, the
  // same spelling a project specifier uses.
  std::string project_identity(dep.owner);
  project_identity += '/';
  project_identity += dep.project;
  const std::string_view member_project =
      pkg::copy_str(ctx.arena, project_identity);
  for (std::string_view member : members) {
    // The spec a member's own diagnostics name: the specifier as
    // written for one member, the specifier with the member filled
    // in for a glob.
    std::string member_spec(dep.spec);
    if (dep.project_glob) {
      member_spec.pop_back();
      member_spec += std::string(member);
    }
    if (!load_dependency(ctx, resolution, dir.join(member), member_spec,
                         member_project, dep.as.empty() ? dep.project : dep.as,
                         dep.as, pkg::project_member_name(member), project,
                         dep.origin, contributed)) {
      return false;
    }
  }
  resolution.visited.pop_back();
  return true;
}

// Loads one path edge: a package directory straight into the
// loader, a project directory through its member list. Only a local
// directory loads from source; any other source joins the
// selection the caller merges, which says why it cannot be read.
bool load_path_edge(PipelineContext& ctx,
                    Resolution& resolution,
                    const path::Path& parent_dir,
                    const pkg::Dependency& dep,
                    const EnclosingProject* enclosing_project,
                    std::vector<const LoadedDependency*>& contributed) {
  if (dep.project_glob || !dep.project.empty()) {
    // A project specifier reads the project from the directory its source
    // names. A specifier with no source names the project the package
    // itself sits in - the member is a sibling, and the project root is
    // where the package already is. The embedded standard library is
    // the exception: its members stage from the table the compiler
    // carries, so a specifier naming `alcy/std` is the selection
    // layer's, never a read of the source tree - not even when the
    // package being built is a member of that source tree.
    const bool embedded_std = dep.owner == "alcy" && dep.project == "std";
    if (!embedded_std && enclosing_project != nullptr &&
        enclosing_project->manifest.owner == dep.owner &&
        enclosing_project->manifest.name == dep.project) {
      return load_project_members(ctx, resolution, enclosing_project->root, dep,
                                  contributed);
    }
    if (dep.source == pkg::DependencySource::Path) {
      return load_project_members(ctx, resolution, parent_dir.join(dep.path),
                                  dep, contributed);
    }
    return true;
  }
  if (dep.source != pkg::DependencySource::Path) {
    return true;
  }
  const path::Path dir = parent_dir.join(dep.path);
  return load_dependency(ctx, resolution, dir, dep.spec, {}, {}, dep.as, {},
                         nullptr, dep.origin, contributed);
}

// The resolution itself: it walks the tables and the run's staged
// dependencies, and `resolve_dependencies` below is the entry a caller
// names.
base::Result<DependencyClosure, diag::Reported> resolve_closure(
    PipelineContext& ctx,
    const path::Path& root,
    const pkg::PackageManifest& manifest,
    const EnclosingProject* enclosing_project) {
  PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(ctx.profiler, "dependencies",
                                           "frontend");
  Resolution resolution{ctx.staged_dependencies()};
  resolution.visited.push_back(root);
  std::vector<const LoadedDependency*> contributed;
  for (u32 i = 0; i < manifest.dependency_count; ++i) {
    if (!load_path_edge(ctx, resolution, root, manifest.dependencies[i],
                        enclosing_project, contributed)) {
      return base::make_err(diag::Reported{});
    }
  }
  return base::make_ok(DependencyClosure(std::move(resolution.entries)));
}

}  // namespace

base::Result<DependencyClosure, diag::Reported> resolve_dependencies(
    PipelineContext& ctx,
    const path::Path& root,
    const pkg::PackageManifest& manifest,
    const EnclosingProject* enclosing_project) {
  return resolve_closure(ctx, root, manifest, enclosing_project);
}

}  // namespace pipeline
