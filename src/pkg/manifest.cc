// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pkg/manifest.h"

#include <algorithm>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "diag/bag.h"
#include "diag/diagnostic.h"
#include "diag/origin.h"
#include "diag/span.h"
#include "diag/suggest.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/mem/arena.h"
#include "i18n/messages.h"
#include "pkg/arena_copy.h"
#include "pkg/toml_span.h"
#include "pkg/version.h"
#include "pkg/version_req.h"
#include "source/source.h"
#include "target/feature.h"
#include "text/suggest.h"

// clang-format off
// Umbrella header provides the .inl implementations; keep it whole.
#include "toml++/toml.hpp"  // IWYU pragma: keep
// Other headers must be included after toml.hpp
#include "toml++/impl/array.hpp"
#include "toml++/impl/key.hpp"
#include "toml++/impl/node.hpp"
#include "toml++/impl/parse_error.hpp"
#include "toml++/impl/parse_result.hpp"
#include "toml++/impl/parser.hpp"
#include "toml++/impl/source_region.hpp"
#include "toml++/impl/table.hpp"
#include "pkg/diag_code.h"
#include "target/target.h"
// clang-format on

namespace pkg {

namespace {

base::Result<Dependency, diag::Reported> parse_dependency(
    diag::DiagBag& bag,
    std::string_view bytes,
    source::FileId file,
    std::string_view filename,
    mem::Arena& arena,
    std::string_view spec,
    const toml::node& node,
    std::optional<diag::Origin> origin = std::nullopt,
    const TomlSpanCache* cache = nullptr);

base::Result<PackageManifest, diag::Reported> semantic_error(
    diag::DiagBag& bag,
    std::string_view bytes,
    source::FileId file,
    std::string_view filename,
    std::string_view message,
    const toml::node* node = nullptr,
    bool whole_file = false) {
  diag::DiagnosticBuilder builder = bag.build<i18n::Key::PkgManifestInvalid>(
      DiagCode::ManifestSemanticError, filename, message);
  if (node != nullptr && file != source::UNKNOWN_FILE) {
    builder.primary(toml_span(bytes, file, node->source()));
  } else if (whole_file && file != source::UNKNOWN_FILE) {
    builder.primary(diag::file_origin(file));
  }
  (void)builder.emit();
  return base::make_err(diag::Reported{});
}

bool known_keys(const toml::table& table,
                std::span<const std::string_view> known,
                diag::DiagBag& bag,
                std::string_view bytes,
                source::FileId file,
                std::string_view filename) {
  bool unknown = false;
  for (const auto& [key, node] : table) {
    const std::string_view name = key.str();
    bool found = false;
    for (const std::string_view candidate : known) {
      if (candidate == name) {
        found = true;
        break;
      }
    }
    if (!found) {
      unknown = true;
      if (file == source::UNKNOWN_FILE) {
        const u32 index = bag.emit<i18n::Key::PkgManifestUnknownKey>(
            DiagCode::ManifestSemanticError, filename, name);
        (void)index;
        continue;
      }
      const diag::Span key_span = toml_key_span(bytes, file, key, node);
      const u32 index =
          diag::emit_did_you_mean<i18n::Key::PkgManifestUnknownKey,
                                  i18n::Key::PkgDidYouMean>(
              bag, DiagCode::ManifestSemanticError, key_span,
              text::best_match(name, known), key_span, filename, name);
      (void)index;
    }
  }
  return !unknown;
}

// Reads an optional string field of a dependency table. Empty and
// non-string values are both errors, since neither can name a source.
base::Result<std::string_view, diag::Reported> dep_string(
    diag::DiagBag& bag,
    std::string_view bytes,
    source::FileId file,
    std::string_view filename,
    std::string_view dep,
    const toml::table& table,
    std::string_view field,
    bool* present) {
  const auto it = table.find(field);
  if (it == table.end()) {
    *present = false;
    return base::make_ok(std::string_view{});
  }
  *present = true;
  const auto value = it->second.value<std::string_view>();
  if (!value.has_value() || value->empty()) {
    diag::DiagnosticBuilder builder =
        bag.build<i18n::Key::PkgDependencyEmptyString>(
            DiagCode::ManifestSemanticError, filename, dep, field);
    if (file != source::UNKNOWN_FILE) {
      builder.primary(toml_span(bytes, file, it->second.source()));
    }
    (void)builder.emit();
    return base::make_err(diag::Reported{});
  }
  return base::make_ok(*value);
}

// Emits one manifest semantic error and returns it; the return type is
// the caller's, so a field parser can fail directly.
template <typename T>
base::Result<T, diag::Reported> manifest_field_error(
    diag::DiagBag& bag,
    std::string_view bytes,
    source::FileId file,
    std::string_view filename,
    std::string_view message,
    const toml::node* node = nullptr) {
  diag::DiagnosticBuilder builder = bag.build<i18n::Key::PkgManifestInvalid>(
      DiagCode::ManifestSemanticError, filename, message);
  if (node != nullptr && file != source::UNKNOWN_FILE) {
    builder.primary(toml_span(bytes, file, node->source()));
  }
  (void)builder.emit();
  return base::make_err(diag::Reported{});
}

// Whether a node is exactly `{ project = true }` (the dotted
// `field.project = true` parses the same), the spelling that takes the
// project's value.
bool is_project_marker(const toml::node& node) {
  const toml::table* const table = node.as_table();
  if (table == nullptr || table->size() != 1) {
    return false;
  }
  const auto project = table->find("project");
  if (project == table->end()) {
    return false;
  }
  const auto value = project->second.value<bool>();
  return value.has_value() && *value;
}

// A string field that may spell `{ project = true }` instead. `present`
// tells a declared value from an absent key, which an empty string
// needs.
struct InheritedString {
  std::string_view text;
  bool present = false;
  bool from_project = false;
};

base::Result<InheritedString, diag::Reported> inherited_string(
    diag::DiagBag& bag,
    std::string_view bytes,
    source::FileId file,
    std::string_view filename,
    mem::Arena& arena,
    const toml::table& table,
    std::string_view field,
    std::string_view bad_message) {
  InheritedString out;
  const auto it = table.find(field);
  if (it == table.end()) {
    return base::make_ok(out);
  }
  if (const auto value = it->second.value<std::string_view>();
      value.has_value()) {
    out.text = copy_str(arena, *value);
    out.present = true;
    return base::make_ok(out);
  }
  if (is_project_marker(it->second)) {
    out.present = true;
    out.from_project = true;
    return base::make_ok(out);
  }
  return manifest_field_error<InheritedString>(bag, bytes, file, filename,
                                               bad_message, &it->second);
}

// The `version` field of a manifest: a string, or `{ project = true }`
// for a member that takes the project's.
struct ManifestVersionField {
  Version version;
  bool present = false;
  bool from_project = false;
};

base::Result<ManifestVersionField, diag::Reported> manifest_version(
    diag::DiagBag& bag,
    std::string_view bytes,
    source::FileId file,
    std::string_view filename,
    const toml::table& table,
    std::string_view bad_shape_message,
    std::string_view field) {
  ManifestVersionField out;
  const auto it = table.find("version");
  if (it == table.end()) {
    return base::make_ok(out);
  }
  if (const auto text = it->second.value<std::string_view>();
      text.has_value()) {
    base::Result<Version, VersionError> parsed = parse_version(*text);
    if (parsed.is_err()) {
      // The written value is the fact the reader needs: a version they
      // meant as `1.0` reads back beside the form the parser accepts.
      const std::string message =
          "invalid " + std::string(field) + " '" + std::string(*text) +
          "'; the form is MAJOR.MINOR.PATCH, like 1.2.3";
      return manifest_field_error<ManifestVersionField>(
          bag, bytes, file, filename, message, &it->second);
    }
    out.version = std::move(parsed).unwrap();
    out.present = true;
    return base::make_ok(out);
  }
  if (is_project_marker(it->second)) {
    out.from_project = true;
    return base::make_ok(out);
  }
  return manifest_field_error<ManifestVersionField>(
      bag, bytes, file, filename, bad_shape_message, &it->second);
}

std::optional<diag::Origin> optional_text_origin(std::string_view bytes,
                                                 source::FileId file,
                                                 const toml::node& node,
                                                 const TomlSpanCache* cache) {
  if (file == source::UNKNOWN_FILE) {
    return std::nullopt;
  }
  return diag::text_origin(toml_span(bytes, file, node.source(), cache));
}

template <i18n::Key K, typename Id, typename... Args>
void emit_dependency(diag::DiagBag& bag,
                     std::string_view bytes,
                     source::FileId file,
                     const toml::node& node,
                     Id id,
                     Args&&... args) {
  diag::DiagnosticBuilder builder =
      bag.build<K>(id, std::forward<Args>(args)...);
  if (file != source::UNKNOWN_FILE) {
    builder.primary(toml_span(bytes, file, node.source()));
  }
  (void)builder.emit();
}

template <i18n::Key K, typename Id, typename... Args>
void emit_dependency(diag::DiagBag& bag,
                     std::string_view bytes,
                     source::FileId file,
                     const toml::key& key,
                     const toml::node& node,
                     Id id,
                     Args&&... args) {
  diag::DiagnosticBuilder builder =
      bag.build<K>(id, std::forward<Args>(args)...);
  if (file != source::UNKNOWN_FILE) {
    builder.primary(toml_key_span(bytes, file, key, node));
  }
  (void)builder.emit();
}

base::Result<Dependency, diag::Reported> parse_dependency(
    diag::DiagBag& bag,
    std::string_view bytes,
    source::FileId file,
    std::string_view filename,
    mem::Arena& arena,
    std::string_view spec,
    const toml::node& node,
    std::optional<diag::Origin> origin,
    const TomlSpanCache* cache) {
  if (!node.is_table()) {
    emit_dependency<i18n::Key::PkgDependencyNotATable>(
        bag, bytes, file, node, DiagCode::ManifestSemanticError, filename,
        spec);
    return base::make_err(diag::Reported{});
  }
  const toml::table& table = *node.as_table();
  // The specifier is one to three slash-separated segments. One is a
  // local directory aliased by the key; two name a package; three name
  // a package in a project, or every member of one with a trailing `/*`.
  // A glob anywhere else is not a pattern the resolver speaks.
  std::string_view segments[3];
  u32 parts = 0;
  usize start = 0;
  while (start <= spec.size() && parts < 4) {
    usize slash = spec.find('/', start);
    if (slash == std::string_view::npos) {
      slash = spec.size();
    }
    if (parts < 3) {
      segments[parts] = spec.substr(start, slash - start);
    }
    ++parts;
    start = slash + 1;
  }
  if (parts < 1 || parts > 3) {
    emit_dependency<i18n::Key::PkgDependencyBadSpecifier>(
        bag, bytes, file, node, DiagCode::ManifestSemanticError, filename,
        spec);
    return base::make_err(diag::Reported{});
  }
  for (u32 i = 0; i < parts; ++i) {
    const bool glob_here = segments[i] == "*";
    if (segments[i].empty() || (glob_here && !(i == 2 && parts == 3))) {
      emit_dependency<i18n::Key::PkgDependencyBadSpecifier>(
          bag, bytes, file, node, DiagCode::ManifestSemanticError, filename,
          spec);
      return base::make_err(diag::Reported{});
    }
  }
  if (parts == 1) {
    // The old shape, unchanged: a local directory under an alias.
    bool has_path = false;
    base::Result<std::string_view, diag::Reported> path =
        dep_string(bag, bytes, file, filename, spec, table, "path", &has_path);
    if (path.is_err()) {
      return base::make_err(diag::Reported{});
    }
    if (!has_path) {
      emit_dependency<i18n::Key::PkgDependencyNeedsPath>(
          bag, bytes, file, node, DiagCode::ManifestSemanticError, filename,
          spec);
      return base::make_err(diag::Reported{});
    }
    Dependency dep = Dependency{
        .spec = copy_str(arena, spec),
        .owner = {},
        .project = {},
        .member = {},
        .project_glob = false,
        .as = {},
        .source = DependencySource::Path,
        .path = copy_str(arena, std::move(path).unwrap()),
        .version = {},
        .version_req = {},
        .git = {},
        .git_ref_kind = {},
        .git_ref = {},
        .registry = {},
        .name = copy_str(arena, spec),
        .origin = origin,
    };
    if (!dep.origin.has_value() && file != source::UNKNOWN_FILE) {
      dep.origin =
          diag::text_origin(toml_span(bytes, file, node.source(), cache));
    }
    return base::make_ok(dep);
  }
  bool has_path = false;
  bool has_version = false;
  bool has_git = false;
  bool has_branch = false;
  bool has_tag = false;
  bool has_rev = false;
  bool has_registry = false;
  base::Result<std::string_view, diag::Reported> path =
      dep_string(bag, bytes, file, filename, spec, table, "path", &has_path);
  base::Result<std::string_view, diag::Reported> version = dep_string(
      bag, bytes, file, filename, spec, table, "version", &has_version);
  base::Result<std::string_view, diag::Reported> git =
      dep_string(bag, bytes, file, filename, spec, table, "git", &has_git);
  base::Result<std::string_view, diag::Reported> branch = dep_string(
      bag, bytes, file, filename, spec, table, "branch", &has_branch);
  base::Result<std::string_view, diag::Reported> tag =
      dep_string(bag, bytes, file, filename, spec, table, "tag", &has_tag);
  base::Result<std::string_view, diag::Reported> rev =
      dep_string(bag, bytes, file, filename, spec, table, "rev", &has_rev);
  base::Result<std::string_view, diag::Reported> registry = dep_string(
      bag, bytes, file, filename, spec, table, "registry", &has_registry);
  bool has_as = false;
  base::Result<std::string_view, diag::Reported> as_name =
      dep_string(bag, bytes, file, filename, spec, table, "as", &has_as);
  if (path.is_err() || version.is_err() || git.is_err() || branch.is_err() ||
      tag.is_err() || rev.is_err() || registry.is_err() || as_name.is_err()) {
    return base::make_err(diag::Reported{});
  }
  const std::string_view path_text = std::move(path).unwrap();
  const std::string_view version_text = std::move(version).unwrap();
  const std::string_view git_text = std::move(git).unwrap();
  const std::string_view branch_text = std::move(branch).unwrap();
  const std::string_view tag_text = std::move(tag).unwrap();
  const std::string_view rev_text = std::move(rev).unwrap();
  const std::string_view registry_text = std::move(registry).unwrap();
  const std::string_view as_text = std::move(as_name).unwrap();
  for (const auto& [key, node] : table) {
    const std::string_view field = key.str();
    constexpr std::string_view DEPENDENCY_FIELDS[] = {
        "path", "version", "git", "branch", "tag", "rev", "registry", "as"};
    bool known_field = false;
    for (const std::string_view candidate : DEPENDENCY_FIELDS) {
      if (candidate == field) {
        known_field = true;
        break;
      }
    }
    if (!known_field) {
      if (file == source::UNKNOWN_FILE) {
        const u32 index = bag.emit<i18n::Key::PkgDependencyUnknownField>(
            DiagCode::ManifestSemanticError, filename, spec, field);
        (void)index;
      } else {
        const diag::Span key_span = toml_key_span(bytes, file, key, node);
        const u32 index =
            diag::emit_did_you_mean<i18n::Key::PkgDependencyUnknownField,
                                    i18n::Key::PkgDidYouMean>(
                bag, DiagCode::ManifestSemanticError, key_span,
                text::best_match(field, DEPENDENCY_FIELDS), key_span, filename,
                spec, field);
        (void)index;
      }
      return base::make_err(diag::Reported{});
    }
    (void)node;
  }
  const u32 refs =
      (has_branch ? 1u : 0u) + (has_tag ? 1u : 0u) + (has_rev ? 1u : 0u);
  if (refs > 1) {
    emit_dependency<i18n::Key::PkgDependencyTooManyRefs>(
        bag, bytes, file, node, DiagCode::ManifestSemanticError, filename,
        spec);
    return base::make_err(diag::Reported{});
  }
  if (refs > 0 && !has_git) {
    emit_dependency<i18n::Key::PkgDependencyRefWithoutRemote>(
        bag, bytes, file, node, DiagCode::ManifestSemanticError, filename,
        spec);
    return base::make_err(diag::Reported{});
  }
  // A `path` beside `git` is the subpath inside the repository; beside
  // `version` it would be two sources at once.
  if (has_version && (has_git || has_path)) {
    emit_dependency<i18n::Key::PkgDependencyTooManySources>(
        bag, bytes, file, node, DiagCode::ManifestSemanticError, filename,
        spec);
    return base::make_err(diag::Reported{});
  }
  VersionReq version_req;
  if (has_version) {
    base::Result<VersionReq, VersionReqError> parsed =
        parse_version_req(version_text);
    if (parsed.is_err()) {
      emit_dependency<i18n::Key::PkgDependencyBadVersion>(
          bag, bytes, file, node, DiagCode::ManifestSemanticError, filename,
          spec);
      return base::make_err(diag::Reported{});
    }
    version_req = std::move(parsed).unwrap();
    // A pre-1.0 range may break on a minor. The rule reads the parsed
    // requirement rather than its spelling: one `Equal` bound is a pin
    // and cannot drift, whatever it was written as, and every other
    // requirement that admits a pre-1.0 version warns. Both spellings
    // parse either way, and the advice belongs to the lint.
    const bool pinned =
        version_req.count == 1 && version_req.bounds[0].op == VersionOp::Equal;
    bool pre_minor = false;
    for (u32 i = 0; i < version_req.count; ++i) {
      if (version_req.bounds[i].version.major == 0) {
        pre_minor = true;
        break;
      }
    }
    if (!pinned && pre_minor) {
      emit_dependency<i18n::Key::PkgDependencyPreMinor>(
          bag, bytes, file, node, DiagCode::PreMinorRequirement, filename,
          spec);
    }
  }
  Dependency dep{
      .spec = copy_str(arena, spec),
      .owner = copy_str(arena, segments[0]),
      .project = {},
      .member = {},
      .project_glob = false,
      .as = has_as ? copy_str(arena, as_text) : std::string_view{},
      .source = DependencySource::Unspecified,
      .path = {},
      .version = {},
      .version_req = version_req,
      .git = {},
      .git_ref_kind = {},
      .git_ref = {},
      .registry = {},
      .name = copy_str(arena, spec),
      .origin = origin,
  };
  if (!dep.origin.has_value() && file != source::UNKNOWN_FILE) {
    dep.origin =
        diag::text_origin(toml_span(bytes, file, node.source(), cache));
  }
  if (parts == 3) {
    dep.project = copy_str(arena, segments[1]);
    if (segments[2] == "*") {
      dep.project_glob = true;
    } else {
      dep.member = copy_str(arena, segments[2]);
    }
  } else {
    // Two segments name a package directly; the project stays empty so
    // selection can tell it from a package in a project.
    dep.member = copy_str(arena, segments[1]);
  }
  if (has_git) {
    dep.source = DependencySource::Git;
    dep.git = copy_str(arena, git_text);
    if (has_path) {
      dep.path = copy_str(arena, path_text);
    }
    if (has_branch) {
      dep.git_ref_kind = "branch";
      dep.git_ref = copy_str(arena, branch_text);
    } else if (has_tag) {
      dep.git_ref_kind = "tag";
      dep.git_ref = copy_str(arena, tag_text);
    } else if (has_rev) {
      dep.git_ref_kind = "rev";
      dep.git_ref = copy_str(arena, rev_text);
    }
  } else if (has_version) {
    dep.source = DependencySource::Registry;
    dep.version = copy_str(arena, version_text);
  } else if (has_path) {
    dep.source = DependencySource::Path;
    dep.path = copy_str(arena, path_text);
  } else {
    dep.source = DependencySource::Unspecified;
  }
  if (has_registry) {
    dep.registry = copy_str(arena, registry_text);
  }
  return base::make_ok(dep);
}

}  // namespace

base::Result<void, ManifestError> verify_manifest(
    const PackageManifest& manifest) {
  if (manifest.name.empty()) {
    return base::make_err(ManifestError::EmptyName);
  }
  // The name is the root a `use` spells: `<package>::<path>` addresses
  // a dependency, and a project member sits at `<owner>/<project>/<name>`.
  // A separator in the name would put the package behind a root no
  // import can reach, and the artifacts it writes under that spelling
  // would read as directories.
  if (manifest.name.find('/') != std::string_view::npos ||
      manifest.name.find("::") != std::string_view::npos) {
    return base::make_err(ManifestError::NameNotASegment);
  }
  if (!manifest.modules.present) {
    return base::make_err(ManifestError::MissingModules);
  }
  // A resolved manifest has a version and no inheritance marker left;
  // anything else crossed this boundary without inherit_from_project.
  if (!manifest.has_version || manifest.version_from_project ||
      manifest.owner_from_project || manifest.license_from_project) {
    return base::make_err(ManifestError::UnresolvedInheritance);
  }
  if (manifest.dependency_count > 0 && manifest.dependencies == nullptr) {
    return base::make_err(ManifestError::NullDependencyArray);
  }
  if (manifest.bin_count > 0 && manifest.bins == nullptr) {
    return base::make_err(ManifestError::NullBinArray);
  }
  if (manifest.modules.include_count > 0 &&
      manifest.modules.include == nullptr) {
    return base::make_err(ManifestError::NullModuleInclude);
  }
  if (manifest.modules.export_count > 0 &&
      manifest.modules.exports == nullptr) {
    return base::make_err(ManifestError::NullModuleExport);
  }
  for (u32 i = 0; i < manifest.dependency_count; ++i) {
    const Dependency& dependency = manifest.dependencies[i];
    if (dependency.name.empty()) {
      return base::make_err(ManifestError::EmptyDependencyName);
    }
    // Only a path source must name a directory; a registry entry may
    // leave the version to latest, and an empty table is for the
    // selection layer to accept or reject.
    if (dependency.source == DependencySource::Path &&
        dependency.path.empty()) {
      return base::make_err(ManifestError::EmptyDependencyPath);
    }
    if (dependency.source == DependencySource::Git && dependency.git.empty()) {
      return base::make_err(ManifestError::EmptyDependencyPath);
    }
  }
  for (u32 i = 0; i < manifest.bin_count; ++i) {
    // A bin name may be empty: it defaults to the package name.
    if (manifest.bins[i].path.empty()) {
      return base::make_err(ManifestError::EmptyBinPath);
    }
  }
  if (manifest.lib != nullptr) {
    // A lib name may be empty, like a bin name.
    if (manifest.lib->path.empty()) {
      return base::make_err(ManifestError::EmptyLibPath);
    }
  }
  for (u32 i = 0; i < manifest.modules.include_count; ++i) {
    if (manifest.modules.include[i].empty()) {
      return base::make_err(ManifestError::EmptyModuleEntry);
    }
  }
  for (u32 i = 0; i < manifest.modules.export_count; ++i) {
    if (manifest.modules.exports[i].empty()) {
      return base::make_err(ManifestError::EmptyModuleEntry);
    }
  }
  if (manifest.project_only_count > 0 && manifest.project_only == nullptr) {
    return base::make_err(ManifestError::NullProjectOnly);
  }
  for (u32 i = 0; i < manifest.project_only_count; ++i) {
    if (manifest.project_only[i].empty()) {
      return base::make_err(ManifestError::EmptyProjectOnlyEntry);
    }
  }
  if (manifest.implement_count > 0 && manifest.implement == nullptr) {
    return base::make_err(ManifestError::NullImplement);
  }
  for (u32 i = 0; i < manifest.implement_count; ++i) {
    if (manifest.implement[i].empty()) {
      return base::make_err(ManifestError::EmptyImplementEntry);
    }
  }
  return base::make_ok();
}

void report_manifest_error(ManifestError error,
                           std::string_view name,
                           diag::DiagBag& bag) {
  std::string_view detail = "invalid manifest";
  switch (error) {
    case ManifestError::EmptyName: detail = "empty [package] name"; break;
    case ManifestError::MissingModules:
      detail = "missing [modules] table";
      break;
    case ManifestError::NullDependencyArray:
      detail = "dependency count without a dependency array";
      break;
    case ManifestError::NullBinArray:
      detail = "bin count without a bin array";
      break;
    case ManifestError::NullModuleInclude:
      detail = "module include count without an include array";
      break;
    case ManifestError::NullModuleExport:
      detail = "module export count without an export array";
      break;
    case ManifestError::NullProjectOnly:
      detail = "sealed spec count without a project-only array";
      break;
    case ManifestError::NullImplement:
      detail = "implemented spec count without an implement array";
      break;
    case ManifestError::EmptyDependencyName:
      detail = "dependency with an empty name";
      break;
    case ManifestError::EmptyDependencyPath:
      detail = "dependency with an empty path";
      break;
    case ManifestError::EmptyBinPath:
      detail = "bin target with an empty path";
      break;
    case ManifestError::EmptyLibPath:
      detail = "lib target with an empty path";
      break;
    case ManifestError::EmptyModuleEntry:
      detail = "module list with an empty entry";
      break;
    case ManifestError::EmptyProjectOnlyEntry:
      detail = "project-only list with an empty entry";
      break;
    case ManifestError::EmptyImplementEntry:
      detail = "implement list with an empty entry";
      break;
    case ManifestError::UnresolvedInheritance:
      detail = "an inherited key was not resolved";
      break;
    case ManifestError::NameNotASegment:
      detail =
          "[package] name must be one module path segment (no `/`, no `::`)";
      break;
  }
  const u32 index = bag.emit<i18n::Key::PkgManifestInvalid>(
      DiagCode::ManifestSemanticError, name, detail);
  (void)index;
}

ManifestKind probe_manifest_kind(std::string_view bytes) {
  const toml::parse_result result = toml::parse(bytes);
  if (!result) {
    return ManifestKind::Unknown;
  }
  const toml::table& root = result.table();
  if (root.find("package") != root.end()) {
    return ManifestKind::Package;
  }
  if (root.find("project") != root.end()) {
    return ManifestKind::Project;
  }
  return ManifestKind::Unknown;
}

std::string_view project_member_name(std::string_view path) {
  const usize slash = path.rfind('/');
  return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

base::Result<void, ProjectError> verify_project_manifest(
    const ProjectManifest& manifest) {
  if (manifest.name.empty()) {
    return base::make_err(ProjectError::EmptyName);
  }
  if (manifest.package_count > 0 && manifest.packages == nullptr) {
    return base::make_err(ProjectError::NullPackageArray);
  }
  // A member's address is its package name, the last segment of its
  // path, so a path has to end in one and names are unique
  for (u32 i = 0; i < manifest.package_count; ++i) {
    const std::string_view path = manifest.packages[i];
    if (path.empty()) {
      return base::make_err(ProjectError::EmptyPackageEntry);
    }
    const std::string_view name = project_member_name(path);
    if (name.empty()) {
      return base::make_err(ProjectError::BadPackageEntry);
    }
    for (u32 j = 0; j < i; ++j) {
      if (manifest.packages[j] == path) {
        return base::make_err(ProjectError::DuplicatePackageEntry);
      }
      if (project_member_name(manifest.packages[j]) == name) {
        return base::make_err(ProjectError::DuplicatePackageName);
      }
    }
  }
  if (manifest.default_run_count > 0 && manifest.default_run == nullptr) {
    return base::make_err(ProjectError::NullDefaultRunArray);
  }
  for (u32 i = 0; i < manifest.default_run_count; ++i) {
    const std::string_view member = manifest.default_run[i];
    if (member.empty()) {
      return base::make_err(ProjectError::EmptyDefaultRunEntry);
    }
    for (u32 j = 0; j < i; ++j) {
      if (manifest.default_run[j] == member) {
        return base::make_err(ProjectError::DuplicateDefaultRunEntry);
      }
    }
    bool listed = false;
    for (u32 j = 0; j < manifest.package_count; ++j) {
      if (manifest.packages[j] == member) {
        listed = true;
        break;
      }
    }
    if (!listed) {
      return base::make_err(ProjectError::DefaultRunNotAMember);
    }
  }
  return base::make_ok();
}

void report_project_error(ProjectError error,
                          std::string_view name,
                          diag::DiagBag& bag) {
  std::string_view detail = "invalid manifest";
  switch (error) {
    case ProjectError::EmptyName: detail = "empty [project] name"; break;
    case ProjectError::NullPackageArray:
      detail = "package count without a package array";
      break;
    case ProjectError::EmptyPackageEntry:
      detail = "[project] package list with an empty entry";
      break;
    case ProjectError::BadPackageEntry:
      detail = "[project] package path that does not end in a name";
      break;
    case ProjectError::DuplicatePackageEntry:
      detail = "duplicate [project] package entry";
      break;
    case ProjectError::DuplicatePackageName:
      detail = "duplicate [project] package name";
      break;
    case ProjectError::NullDefaultRunArray:
      detail = "default_run count without an array";
      break;
    case ProjectError::EmptyDefaultRunEntry:
      detail = "[project] default_run with an empty entry";
      break;
    case ProjectError::DuplicateDefaultRunEntry:
      detail = "duplicate [project] default_run entry";
      break;
    case ProjectError::DefaultRunNotAMember:
      detail = "[project] default_run entry not listed in packages";
      break;
  }
  const u32 index = bag.emit<i18n::Key::PkgManifestInvalid>(
      DiagCode::ManifestSemanticError, name, detail);
  (void)index;
}

base::Result<void, InheritError> inherit_from_project(
    PackageManifest& member,
    const ProjectManifest& project) {
  if (member.owner_from_project) {
    member.owner = project.owner;
    member.owner_from_project = false;
  }
  if (member.license_from_project) {
    member.license = project.license;
    member.license_from_project = false;
  }
  if (member.version_from_project) {
    if (!project.has_version) {
      return base::make_err(InheritError::ProjectVersionMissing);
    }
    member.version = project.version;
    member.version_from_project = false;
    member.has_version = true;
  }
  return base::make_ok();
}

void report_inherit_error(InheritError error,
                          const PackageManifest& member,
                          const ProjectManifest& project,
                          std::string_view name,
                          diag::DiagBag& bag) {
  std::string_view detail = "invalid manifest";
  bool project_at_fault = false;
  switch (error) {
    case InheritError::ProjectVersionMissing:
      detail = "inherits a version, but the project declares none";
      project_at_fault = true;
      break;
  }
  diag::DiagnosticBuilder builder = bag.build<i18n::Key::PkgManifestInvalid>(
      DiagCode::ManifestSemanticError, name, detail);
  if (member.version_origin.has_value()) {
    builder.primary(*member.version_origin);
  }
  if (project_at_fault && project.document.has_value()) {
    builder.related(
        *project.document,
        i18n::text<i18n::Key::PkgProjectDeclaresNoVersion>(bag.language()));
  }
  (void)builder.emit();
}

// Reports a TOML syntax failure with its source span.
diag::Reported toml_syntax_error(diag::DiagBag& bag,
                                 std::string_view bytes,
                                 source::FileId file,
                                 const toml::parse_error& error) {
  const u32 index = bag.emit<i18n::Key::PkgTomlSyntaxError>(
      DiagCode::ManifestSyntaxError, toml_span(bytes, file, error.source()),
      error.description());
  (void)index;
  return diag::Reported{};
}

base::Result<ProjectManifest, diag::Reported> project_semantic_error(
    diag::DiagBag& bag,
    std::string_view bytes,
    source::FileId file,
    std::string_view filename,
    std::string_view message,
    const toml::node* node = nullptr,
    bool whole_file = false) {
  diag::DiagnosticBuilder builder = bag.build<i18n::Key::PkgManifestInvalid>(
      DiagCode::ManifestSemanticError, filename, message);
  if (node != nullptr && file != source::UNKNOWN_FILE) {
    builder.primary(toml_span(bytes, file, node->source()));
  } else if (whole_file && file != source::UNKNOWN_FILE) {
    builder.primary(diag::file_origin(file));
  }
  (void)builder.emit();
  return base::make_err(diag::Reported{});
}

base::Result<PackageManifest, diag::Reported> parse_manifest(
    std::string_view bytes,
    std::string_view filename,
    source::FileId file,
    diag::DiagBag& bag,
    mem::Arena& arena) {
  toml::parse_result result = toml::parse(bytes, filename);
  if (!result) {
    return base::make_err(toml_syntax_error(bag, bytes, file, result.error()));
  }

  const TomlSpanCache spans{bytes, file};
  const toml::table& root = result.table();
  const auto pkg_it = root.find("package");
  if (pkg_it == root.end() || !pkg_it->second.is_table()) {
    // A project manifest names the same file, so reaching for the wrong
    // parser names the kind it found rather than just the table absent.
    const auto project_it = root.find("project");
    if (project_it != root.end() && project_it->second.is_table()) {
      return semantic_error(bag, bytes, file, filename,
                            "is a project manifest, not a package manifest");
    }
    return semantic_error(bag, bytes, file, filename, "missing [package] table",
                          nullptr, true);
  }
  constexpr std::string_view ROOT_KEYS[] = {
      "package", "modules", "dependencies", "bin", "lib", "spec", "target"};
  if (!known_keys(root, ROOT_KEYS, bag, bytes, file, filename)) {
    return base::make_err(diag::Reported{});
  }
  const toml::table* const pkg_table = pkg_it->second.as_table();
  constexpr std::string_view PACKAGE_KEYS[] = {"name",    "version", "owner",
                                               "license", "edition", "targets"};
  if (!known_keys(*pkg_table, PACKAGE_KEYS, bag, bytes, file, filename)) {
    return base::make_err(diag::Reported{});
  }

  const auto name_it = pkg_table->find("name");
  if (name_it == pkg_table->end()) {
    return semantic_error(bag, bytes, file, filename, "missing [package] name",
                          &pkg_it->second);
  }
  const auto name = name_it->second.value<std::string_view>();
  if (!name.has_value() || name->empty()) {
    return semantic_error(bag, bytes, file, filename,
                          "[package] name must be a string", &name_it->second);
  }

  base::Result<ManifestVersionField, diag::Reported> version_field =
      manifest_version(
          bag, bytes, file, filename, *pkg_table,
          "[package] version must be a string or { project = true }",
          "[package] version");
  if (version_field.is_err()) {
    return base::make_err(diag::Reported{});
  }
  const ManifestVersionField version = std::move(version_field).unwrap();
  if (!version.present && !version.from_project) {
    return semantic_error(bag, bytes, file, filename,
                          "missing [package] version", &pkg_it->second);
  }

  base::Result<InheritedString, diag::Reported> owner_field = inherited_string(
      bag, bytes, file, filename, arena, *pkg_table, "owner",
      "[package] owner must be a string or { project = true }");
  if (owner_field.is_err()) {
    return base::make_err(diag::Reported{});
  }
  const InheritedString owner = std::move(owner_field).unwrap();

  base::Result<InheritedString, diag::Reported> license_field =
      inherited_string(
          bag, bytes, file, filename, arena, *pkg_table, "license",
          "[package] license must be a string or { project = true }");
  if (license_field.is_err()) {
    return base::make_err(diag::Reported{});
  }
  const InheritedString license = std::move(license_field).unwrap();
  if (!license.present && !license.from_project) {
    return semantic_error(bag, bytes, file, filename,
                          "missing [package] license", &pkg_it->second);
  }

  std::string_view edition;
  const auto edition_it = pkg_table->find("edition");
  if (edition_it != pkg_table->end()) {
    const auto edition_text = edition_it->second.value<std::string_view>();
    if (!edition_text.has_value()) {
      return semantic_error(bag, bytes, file, filename,
                            "[package] edition must be a string",
                            &edition_it->second);
    }
    edition = copy_str(arena, *edition_text);
  }

  std::string_view* target_storage = nullptr;
  diag::Origin* target_origin_storage = nullptr;
  std::string_view* feature_storage = nullptr;
  diag::Origin* feature_origin_storage = nullptr;
  u32 feature_count = 0;
  // The [target] table's features: the CPU features the build promises
  // the code may use. Names must be in the toolchain's feature table
  // for some arch; whether the set fits the build's own arch is a
  // pipeline question, which reads the arch next to the feature.
  const auto target_table_it = root.find("target");
  if (target_table_it != root.end()) {
    if (!target_table_it->second.is_table()) {
      return semantic_error(bag, bytes, file, filename,
                            "[target] must be a table",
                            &target_table_it->second);
    }
    const auto features_it =
        target_table_it->second.as_table()->find("features");
    if (features_it != target_table_it->second.as_table()->end()) {
      const auto names = features_it->second.as_array();
      if (!names) {
        return semantic_error(bag, bytes, file, filename,
                              "[target] features must be an array of strings",
                              &features_it->second);
      }
      for (const auto& entry : *names) {
        const auto name = entry.value<std::string_view>();
        if (!name.has_value() || name->empty()) {
          return semantic_error(
              bag, bytes, file, filename,
              "[target] features must be an array of non-empty strings",
              &entry);
        }
        if (target::find_feature(*name) == nullptr) {
          std::vector<std::string_view> spellings;
          for (const target::Feature& feature : target::KNOWN_FEATURES) {
            spellings.push_back(feature.name);
          }
          const std::optional<std::string_view> candidate =
              file != source::UNKNOWN_FILE ? text::best_match(*name, spellings)
                                           : std::nullopt;
          const diag::Span value_span = toml_span(bytes, file, entry.source());
          const diag::Span inner{.file = value_span.file,
                                 .offset = value_span.offset + 1,
                                 .length = value_span.length >= 2
                                               ? value_span.length - 2
                                               : value_span.length};
          diag::DiagnosticBuilder builder =
              bag.build<i18n::Key::PkgManifestInvalid>(
                  DiagCode::ManifestSemanticError, filename,
                  std::string("[target] features: entry '") +
                      std::string(*name) +
                      "' is not a CPU feature the toolchain knows");
          if (candidate.has_value()) {
            const diag::TextEdit edit{.span = inner, .replacement = *candidate};
            builder.primary(value_span)
                .suggestion<i18n::Key::PkgDidYouMean>(
                    diag::FixKind::QuickFix,
                    diag::Applicability::MaybeIncorrect,
                    std::span<const diag::TextEdit>{&edit, 1}, *candidate);
          } else {
            builder.primary(value_span);
          }
          (void)builder.emit();
          return base::make_err(diag::Reported{});
        }
        ++feature_count;
      }
      if (feature_count > 0) {
        feature_storage = static_cast<std::string_view*>(
            arena.alloc(sizeof(std::string_view) * feature_count));
        if (file != source::UNKNOWN_FILE) {
          feature_origin_storage = static_cast<diag::Origin*>(
              arena.alloc(sizeof(diag::Origin) * feature_count));
        }
        u32 i = 0;
        for (const auto& entry : *names) {
          const auto text = entry.value<std::string_view>().value_or("");
          feature_storage[i] = copy_str(arena, text);
          if (feature_origin_storage != nullptr) {
            const std::optional<diag::Origin> origin =
                optional_text_origin(bytes, file, entry, &spans);
            if (origin.has_value()) {
              feature_origin_storage[i] = *origin;
            }
          }
          ++i;
        }
      }
    }
  }
  u32 target_count = 0;
  const auto targets_it = pkg_table->find("targets");
  if (targets_it != pkg_table->end()) {
    const auto triples = targets_it->second.as_array();
    if (!triples) {
      return semantic_error(bag, bytes, file, filename,
                            "[package] targets must be an array of strings",
                            &targets_it->second);
    }
    for (const auto& entry : *triples) {
      const auto triple = entry.value<std::string_view>();
      if (!triple.has_value() || triple->empty()) {
        return semantic_error(
            bag, bytes, file, filename,
            "[package] targets must be an array of non-empty strings", &entry);
      }
      if (target::find(*triple) == nullptr) {
        std::string known;
        std::vector<std::string_view> triples;
        for (const target::Descriptor& d : target::KNOWN_TARGETS) {
          if (!known.empty()) {
            known += ", ";
          }
          known += d.triple;
          triples.push_back(d.triple);
        }
        const std::string message =
            std::string("[package] targets: entry '") + std::string(*triple) +
            "' is not a target the toolchain knows; known targets: " + known;
        // The candidate is one known triple away; a manifest parsed
        // without a file has no span to rewrite, so it reads the
        // message alone.
        const std::optional<std::string_view> candidate =
            file != source::UNKNOWN_FILE ? text::best_match(*triple, triples)
                                         : std::nullopt;
        if (!candidate.has_value()) {
          return semantic_error(bag, bytes, file, filename, message, &entry);
        }
        const diag::Span value_span = toml_span(bytes, file, entry.source());
        // The region covers the quoted literal; the fix rewrites the
        // text between the quotes.
        const diag::Span inner{.file = value_span.file,
                               .offset = value_span.offset + 1,
                               .length = value_span.length >= 2
                                             ? value_span.length - 2
                                             : value_span.length};
        diag::DiagnosticBuilder builder =
            bag.build<i18n::Key::PkgManifestInvalid>(
                DiagCode::ManifestSemanticError, filename, message);
        const diag::TextEdit edit{.span = inner, .replacement = *candidate};
        builder.primary(value_span)
            .suggestion<i18n::Key::PkgDidYouMean>(
                diag::FixKind::QuickFix, diag::Applicability::MaybeIncorrect,
                std::span<const diag::TextEdit>{&edit, 1}, *candidate);
        (void)builder.emit();
        return base::make_err(diag::Reported{});
      }
      ++target_count;
    }
    if (target_count > 0) {
      target_storage = static_cast<std::string_view*>(
          arena.alloc(sizeof(std::string_view) * target_count));
      if (file != source::UNKNOWN_FILE) {
        target_origin_storage = static_cast<diag::Origin*>(
            arena.alloc(sizeof(diag::Origin) * target_count));
      }
      u32 i = 0;
      for (const auto& entry : *triples) {
        const auto text = entry.value<std::string_view>().value_or("");
        target_storage[i] = copy_str(arena, text);
        if (target_origin_storage != nullptr) {
          const std::optional<diag::Origin> origin =
              optional_text_origin(bytes, file, entry, &spans);
          if (origin.has_value()) {
            target_origin_storage[i] = *origin;
          }
        }
        ++i;
      }
    }
  }

  // Two passes so the dependency array needs no growth logic.
  u32 dependency_count = 0;
  const toml::table* deps_table = nullptr;
  const auto deps_it = root.find("dependencies");
  if (deps_it != root.end()) {
    if (!deps_it->second.is_table()) {
      return semantic_error(bag, bytes, file, filename,
                            "[dependencies] must be a table", &deps_it->second);
    }
    deps_table = deps_it->second.as_table();
    for (const auto& [key, node] : *deps_table) {
      (void)key;
      (void)node;
      ++dependency_count;
    }
  }

  Dependency* const dependencies =
      dependency_count > 0
          ? static_cast<Dependency*>(arena.alloc(
                sizeof(Dependency) * dependency_count, alignof(Dependency)))
          : nullptr;
  u32 filled = 0;
  if (deps_table != nullptr) {
    for (const auto& [key, node] : *deps_table) {
      const std::string_view dep_name = key.str();
      base::Result<Dependency, diag::Reported> parsed =
          parse_dependency(bag, bytes, file, filename, arena, dep_name, node,
                           std::nullopt, &spans);
      if (parsed.is_err()) {
        return base::make_err(diag::Reported{});
      }
      dependencies[filled++] = std::move(parsed).unwrap();
    }
  }

  u32 bin_count = 0;
  const toml::array* bins_array = nullptr;
  const auto bins_it = root.find("bin");
  if (bins_it != root.end()) {
    if (!bins_it->second.is_array()) {
      return semantic_error(bag, bytes, file, filename,
                            "[[bin]] must be an array of tables",
                            &bins_it->second);
    }
    bins_array = bins_it->second.as_array();
    bin_count = static_cast<u32>(bins_array->size());
  }

  BinTarget* const bins =
      bin_count > 0 ? static_cast<BinTarget*>(arena.alloc(
                          sizeof(BinTarget) * bin_count, alignof(BinTarget)))
                    : nullptr;
  u32 bin_filled = 0;
  if (bins_array != nullptr) {
    for (const toml::node& node : *bins_array) {
      if (!node.is_table()) {
        return semantic_error(bag, bytes, file, filename,
                              "[[bin]] entries must be tables", &node);
      }
      const toml::table* const bin_table = node.as_table();
      constexpr std::string_view TARGET_KEYS[] = {"path", "name"};
      if (!known_keys(*bin_table, TARGET_KEYS, bag, bytes, file, filename)) {
        return base::make_err(diag::Reported{});
      }
      const auto path_it = bin_table->find("path");
      if (path_it == bin_table->end()) {
        return semantic_error(bag, bytes, file, filename,
                              "[[bin]] entry needs a path", &node);
      }
      const auto bin_path = path_it->second.value<std::string_view>();
      if (!bin_path.has_value() || bin_path->empty()) {
        return semantic_error(bag, bytes, file, filename,
                              "[[bin]] path must be a string",
                              &path_it->second);
      }
      std::string_view bin_name;
      const auto name_it = bin_table->find("name");
      if (name_it != bin_table->end()) {
        const auto name_value = name_it->second.value<std::string_view>();
        if (!name_value.has_value() || name_value->empty()) {
          return semantic_error(bag, bytes, file, filename,
                                "[[bin]] name must be a string",
                                &name_it->second);
        }
        bin_name = copy_str(arena, *name_value);
      }
      bins[bin_filled++] = BinTarget{
          .name = bin_name,
          .path = copy_str(arena, *bin_path),
          .origin = optional_text_origin(bytes, file, path_it->second, &spans),
      };
    }
  }

  // The [lib] table is optional and singular: one library per
  // package, naming its root module the way a bin names its entry.
  LibTarget* lib = nullptr;
  const auto lib_it = root.find("lib");
  if (lib_it != root.end()) {
    if (!lib_it->second.is_table()) {
      return semantic_error(bag, bytes, file, filename, "[lib] must be a table",
                            &lib_it->second);
    }
    const toml::table* const lib_table = lib_it->second.as_table();
    const auto lib_path_it = lib_table->find("path");
    if (lib_path_it == lib_table->end()) {
      return semantic_error(bag, bytes, file, filename,
                            "[lib] entry needs a path", &lib_it->second);
    }
    const auto lib_path = lib_path_it->second.value<std::string_view>();
    if (!lib_path.has_value() || lib_path->empty()) {
      return semantic_error(bag, bytes, file, filename,
                            "[lib] path must be a string",
                            &lib_path_it->second);
    }
    std::string_view lib_name;
    const auto lib_name_it = lib_table->find("name");
    if (lib_name_it != lib_table->end()) {
      const auto lib_name_value = lib_name_it->second.value<std::string_view>();
      if (!lib_name_value.has_value() || lib_name_value->empty()) {
        return semantic_error(bag, bytes, file, filename,
                              "[lib] name must be a string",
                              &lib_name_it->second);
      }
      lib_name = copy_str(arena, *lib_name_value);
    }
    lib = static_cast<LibTarget*>(
        arena.alloc(sizeof(LibTarget), alignof(LibTarget)));
    *lib = LibTarget{
        .name = lib_name,
        .path = copy_str(arena, *lib_path),
        .origin =
            optional_text_origin(bytes, file, lib_path_it->second, &spans),
    };
  }

  // The [modules] table is required. A wildcard include keeps short
  // manifests convenient without leaving module membership implicit.
  ModuleSet modules;
  const auto modules_it = root.find("modules");
  if (modules_it == root.end()) {
    modules.wildcard = true;
  } else {
    if (!modules_it->second.is_table()) {
      return semantic_error(bag, bytes, file, filename,
                            "[modules] must be a table", &modules_it->second);
    }
    modules.present = true;
    modules.origin =
        optional_text_origin(bytes, file, modules_it->second, &spans);
    const toml::table* const modules_table = modules_it->second.as_table();
    constexpr std::string_view MODULE_KEYS[] = {"include", "export"};
    if (!known_keys(*modules_table, MODULE_KEYS, bag, bytes, file, filename)) {
      return base::make_err(diag::Reported{});
    }
    const auto include_it = modules_table->find("include");
    if (include_it != modules_table->end()) {
      if (!include_it->second.is_array()) {
        return semantic_error(bag, bytes, file, filename,
                              "[modules] include must be an array",
                              &include_it->second);
      }
      const toml::array* const include_array = include_it->second.as_array();
      const u32 include_count = static_cast<u32>(include_array->size());
      std::string_view* const include =
          include_count > 0 ? static_cast<std::string_view*>(arena.alloc(
                                  sizeof(std::string_view) * include_count,
                                  alignof(std::string_view)))
                            : nullptr;
      u32 include_filled = 0;
      diag::Origin* const include_origins =
          include_count > 0 && file != source::UNKNOWN_FILE
              ? static_cast<diag::Origin*>(
                    arena.alloc(sizeof(diag::Origin) * include_count))
              : nullptr;
      std::unordered_set<std::string_view> include_seen;
      for (const toml::node& node : *include_array) {
        const auto entry = node.value<std::string_view>();
        if (!entry.has_value() || entry->empty()) {
          return semantic_error(bag, bytes, file, filename,
                                "[modules] include entries must be strings",
                                &node);
        }
        if (*entry == "*") {
          // Repeating the wildcard says nothing new, so it is not a
          // duplicate the way repeating a name is.
          modules.wildcard = true;
          continue;
        }
        if (!include_seen.insert(*entry).second) {
          return semantic_error(bag, bytes, file, filename,
                                "duplicate [modules] include entry", &node);
        }
        include[include_filled] = copy_str(arena, *entry);
        if (include_origins != nullptr) {
          const std::optional<diag::Origin> origin =
              optional_text_origin(bytes, file, node, &spans);
          if (origin.has_value()) {
            include_origins[include_filled] = *origin;
          }
        }
        ++include_filled;
      }
      modules.include = include;
      modules.include_count = include_filled;
      modules.include_origins = include_origins;
    } else {
      modules.wildcard = true;
    }
    const auto export_it = modules_table->find("export");
    if (export_it != modules_table->end()) {
      if (!export_it->second.is_array()) {
        return semantic_error(bag, bytes, file, filename,
                              "[modules] export must be an array",
                              &export_it->second);
      }
      const toml::array* const export_array = export_it->second.as_array();
      const u32 export_count = static_cast<u32>(export_array->size());
      std::string_view* const exports =
          export_count > 0 ? static_cast<std::string_view*>(arena.alloc(
                                 sizeof(std::string_view) * export_count,
                                 alignof(std::string_view)))
                           : nullptr;
      u32 export_filled = 0;
      for (const toml::node& node : *export_array) {
        const auto entry = node.value<std::string_view>();
        if (!entry.has_value() || entry->empty()) {
          return semantic_error(bag, bytes, file, filename,
                                "[modules] export entries must be strings",
                                &node);
        }
        exports[export_filled++] = copy_str(arena, *entry);
      }
      modules.exports = exports;
      modules.export_count = export_filled;
    }
  }

  // The [spec] table names the specs this package seals to its project,
  // so only packages of that project may implement them.
  // `implement` is the implementing side's reserved key; until its
  // slice accepts it, naming it is an error rather than a no-op.
  const std::string_view* project_only = nullptr;
  u32 project_only_count = 0;
  const std::string_view* implement = nullptr;
  u32 implement_count = 0;
  const auto spec_it = root.find("spec");
  if (spec_it != root.end()) {
    if (!spec_it->second.is_table()) {
      return semantic_error(bag, bytes, file, filename,
                            "[spec] must be a table", &spec_it->second);
    }
    const toml::table* const spec_table = spec_it->second.as_table();
    for (const auto& [key, node] : *spec_table) {
      const std::string_view field = key.str();
      if (field == "project-only") {
        if (!node.is_array()) {
          diag::DiagnosticBuilder builder =
              bag.build<i18n::Key::PkgSpecProjectOnlyNotStrings>(
                  DiagCode::ManifestSemanticError, filename);
          if (file != source::UNKNOWN_FILE) {
            builder.primary(toml_span(bytes, file, node.source(), &spans));
          }
          (void)builder.emit();
          return base::make_err(diag::Reported{});
        }
        const toml::array* const array = node.as_array();
        const u32 count = static_cast<u32>(array->size());
        std::string_view* const names =
            count > 0 ? static_cast<std::string_view*>(
                            arena.alloc(sizeof(std::string_view) * count,
                                        alignof(std::string_view)))
                      : nullptr;
        u32 filled = 0;
        std::unordered_set<std::string_view> seen;
        for (const toml::node& entry : *array) {
          const auto text = entry.value<std::string_view>();
          if (!text.has_value() || text->empty()) {
            diag::DiagnosticBuilder builder =
                bag.build<i18n::Key::PkgSpecProjectOnlyNotStrings>(
                    DiagCode::ManifestSemanticError, filename);
            if (file != source::UNKNOWN_FILE) {
              builder.primary(toml_span(bytes, file, entry.source()));
            }
            (void)builder.emit();
            return base::make_err(diag::Reported{});
          }
          if (!seen.insert(*text).second) {
            diag::DiagnosticBuilder builder =
                bag.build<i18n::Key::PkgSpecProjectOnlyDuplicate>(
                    DiagCode::ManifestSemanticError, filename, *text);
            if (file != source::UNKNOWN_FILE) {
              builder.primary(toml_span(bytes, file, entry.source()));
            }
            (void)builder.emit();
            return base::make_err(diag::Reported{});
          }
          names[filled++] = copy_str(arena, *text);
        }
        project_only = names;
        project_only_count = filled;
        continue;
      }
      if (field == "implement") {
        // The implementing side: specs this package's own seal lets it
        // implement (`implement = ["PartialEq"]`).
        if (!node.is_array()) {
          diag::DiagnosticBuilder builder =
              bag.build<i18n::Key::PkgSpecImplementNotStrings>(
                  DiagCode::ManifestSemanticError, filename);
          if (file != source::UNKNOWN_FILE) {
            builder.primary(toml_span(bytes, file, node.source(), &spans));
          }
          (void)builder.emit();
          return base::make_err(diag::Reported{});
        }
        const toml::array* const array = node.as_array();
        const u32 count = static_cast<u32>(array->size());
        std::string_view* const names =
            count > 0 ? static_cast<std::string_view*>(
                            arena.alloc(sizeof(std::string_view) * count,
                                        alignof(std::string_view)))
                      : nullptr;
        u32 filled = 0;
        std::unordered_set<std::string_view> seen;
        for (const toml::node& entry : *array) {
          const auto text = entry.value<std::string_view>();
          if (!text.has_value() || text->empty()) {
            diag::DiagnosticBuilder builder =
                bag.build<i18n::Key::PkgSpecImplementNotStrings>(
                    DiagCode::ManifestSemanticError, filename);
            if (file != source::UNKNOWN_FILE) {
              builder.primary(toml_span(bytes, file, entry.source()));
            }
            (void)builder.emit();
            return base::make_err(diag::Reported{});
          }
          if (!seen.insert(*text).second) {
            diag::DiagnosticBuilder builder =
                bag.build<i18n::Key::PkgSpecImplementDuplicate>(
                    DiagCode::ManifestSemanticError, filename, *text);
            if (file != source::UNKNOWN_FILE) {
              builder.primary(toml_span(bytes, file, entry.source()));
            }
            (void)builder.emit();
            return base::make_err(diag::Reported{});
          }
          names[filled++] = copy_str(arena, *text);
        }
        implement = names;
        implement_count = filled;
        continue;
      }
      constexpr std::string_view SPEC_KEYS[] = {"project-only", "implement"};
      if (file == source::UNKNOWN_FILE) {
        const u32 index = bag.emit<i18n::Key::PkgSpecUnknownKey>(
            DiagCode::ManifestSemanticError, filename, field);
        (void)index;
        return base::make_err(diag::Reported{});
      }
      const diag::Span key_span = toml_key_span(bytes, file, key, node, &spans);
      const u32 index = diag::emit_did_you_mean<i18n::Key::PkgSpecUnknownKey,
                                                i18n::Key::PkgDidYouMean>(
          bag, DiagCode::ManifestSemanticError, key_span,
          text::best_match(field, SPEC_KEYS), key_span, filename, field);
      (void)index;
      return base::make_err(diag::Reported{});
    }
  }

  return base::make_ok(PackageManifest{
      .name = copy_str(arena, *name),
      .version = version.version,
      .has_version = version.present,
      .version_from_project = version.from_project,
      .edition = edition,
      .owner = owner.text,
      .owner_from_project = owner.from_project,
      .license = license.text,
      .license_from_project = license.from_project,
      .dependencies = dependencies,
      .dependency_count = dependency_count,
      .bins = bins,
      .bin_count = bin_count,
      .lib = lib,
      .modules = modules,
      .targets = target_storage,
      .target_count = target_count,
      .target_origins = target_origin_storage,
      .targets_origin =
          targets_it == pkg_table->end()
              ? std::optional<diag::Origin>(std::nullopt)
              : optional_text_origin(bytes, file, targets_it->second, &spans),
      .features = feature_storage,
      .feature_count = feature_count,
      .feature_origins = feature_origin_storage,
      .project_only = project_only,
      .project_only_count = project_only_count,
      .implement = implement,
      .implement_count = implement_count,
      .document = file == source::UNKNOWN_FILE
                      ? std::optional<diag::Origin>(std::nullopt)
                      : std::optional<diag::Origin>(diag::file_origin(file)),
      .name_origin = optional_text_origin(bytes, file, name_it->second, &spans),
      .version_origin =
          pkg_table->find("version") == pkg_table->end()
              ? std::optional<diag::Origin>(std::nullopt)
              : optional_text_origin(
                    bytes, file, pkg_table->find("version")->second, &spans),
      .owner_origin =
          pkg_table->find("owner") == pkg_table->end()
              ? std::optional<diag::Origin>(std::nullopt)
              : optional_text_origin(bytes, file,
                                     pkg_table->find("owner")->second, &spans),
      .license_origin =
          pkg_table->find("license") == pkg_table->end()
              ? std::optional<diag::Origin>(std::nullopt)
              : optional_text_origin(
                    bytes, file, pkg_table->find("license")->second, &spans),
  });
}

base::Result<ProjectManifest, diag::Reported> parse_project_manifest(
    std::string_view bytes,
    std::string_view filename,
    source::FileId file,
    diag::DiagBag& bag,
    mem::Arena& arena) {
  toml::parse_result result = toml::parse(bytes, filename);
  if (!result) {
    return base::make_err(toml_syntax_error(bag, bytes, file, result.error()));
  }

  const TomlSpanCache spans{bytes, file};
  const toml::table& root = result.table();
  if (root.find("package") != root.end()) {
    return project_semantic_error(
        bag, bytes, file, filename,
        "is a package manifest, not a project manifest", nullptr, true);
  }
  constexpr std::string_view PROJECT_ROOT_KEYS[] = {"project"};
  if (!known_keys(root, PROJECT_ROOT_KEYS, bag, bytes, file, filename) ||
      bag.has_errors()) {
    return base::make_err(diag::Reported{});
  }
  const auto project_it = root.find("project");
  if (project_it == root.end() || !project_it->second.is_table()) {
    return project_semantic_error(bag, bytes, file, filename,
                                  "missing [project] table", nullptr, true);
  }
  const toml::table* const project_table = project_it->second.as_table();
  constexpr std::string_view SUITE_KEYS[] = {
      "name", "owner", "version", "license", "packages", "default_run"};
  if (!known_keys(*project_table, SUITE_KEYS, bag, bytes, file, filename)) {
    return base::make_err(diag::Reported{});
  }

  base::Result<InheritedString, diag::Reported> owner_field =
      inherited_string(bag, bytes, file, filename, arena, *project_table,
                       "owner", "[project] owner must be a string");
  if (owner_field.is_err()) {
    return base::make_err(diag::Reported{});
  }
  const InheritedString owner = std::move(owner_field).unwrap();
  if (owner.from_project) {
    return project_semantic_error(bag, bytes, file, filename,
                                  "[project] owner cannot be inherited");
  }

  base::Result<ManifestVersionField, diag::Reported> version_field =
      manifest_version(bag, bytes, file, filename, *project_table,
                       "[project] version must be a string",
                       "[project] version");
  if (version_field.is_err()) {
    return base::make_err(diag::Reported{});
  }
  const ManifestVersionField version = std::move(version_field).unwrap();
  if (version.from_project) {
    return project_semantic_error(bag, bytes, file, filename,
                                  "[project] version cannot be inherited");
  }

  base::Result<InheritedString, diag::Reported> license_field =
      inherited_string(bag, bytes, file, filename, arena, *project_table,
                       "license", "[project] license must be a string");
  if (license_field.is_err()) {
    return base::make_err(diag::Reported{});
  }
  const InheritedString license = std::move(license_field).unwrap();
  if (license.from_project) {
    return project_semantic_error(bag, bytes, file, filename,
                                  "[project] license cannot be inherited");
  }

  const auto name_it = project_table->find("name");
  if (name_it == project_table->end()) {
    return project_semantic_error(bag, bytes, file, filename,
                                  "missing [project] name",
                                  &project_it->second);
  }
  const auto name = name_it->second.value<std::string_view>();
  if (!name.has_value() || name->empty()) {
    return project_semantic_error(bag, bytes, file, filename,
                                  "[project] name must be a string",
                                  &name_it->second);
  }

  if (!license.present) {
    return project_semantic_error(bag, bytes, file, filename,
                                  "missing [project] license",
                                  &project_it->second);
  }

  const auto packages_it = project_table->find("packages");
  if (packages_it == project_table->end()) {
    return project_semantic_error(bag, bytes, file, filename,
                                  "missing [project] packages",
                                  &project_it->second);
  }
  if (!packages_it->second.is_array()) {
    return project_semantic_error(bag, bytes, file, filename,
                                  "[project] packages must be an array",
                                  &packages_it->second);
  }
  const toml::array* const packages_array = packages_it->second.as_array();
  const u32 package_count = static_cast<u32>(packages_array->size());
  std::string_view* const packages =
      package_count > 0 ? static_cast<std::string_view*>(arena.alloc(
                              sizeof(std::string_view) * package_count,
                              alignof(std::string_view)))
                        : nullptr;
  u32 filled = 0;
  for (const toml::node& node : *packages_array) {
    const auto entry = node.value<std::string_view>();
    if (!entry.has_value() || entry->empty()) {
      return project_semantic_error(bag, bytes, file, filename,
                                    "[project] package entries must be strings",
                                    &node);
    }
    for (u32 i = 0; i < filled; ++i) {
      if (packages[i] == *entry) {
        return project_semantic_error(bag, bytes, file, filename,
                                      "duplicate [project] package entry",
                                      &node);
      }
    }
    packages[filled++] = copy_str(arena, *entry);
  }

  const auto default_run_it = project_table->find("default_run");
  const std::string_view* default_run = nullptr;
  u32 default_run_count = 0;
  bool has_default_run = default_run_it != project_table->end();
  if (has_default_run) {
    if (!default_run_it->second.is_array()) {
      return project_semantic_error(bag, bytes, file, filename,
                                    "[project] default_run must be an array",
                                    &default_run_it->second);
    }
    const toml::array* const run_array = default_run_it->second.as_array();
    default_run_count = static_cast<u32>(run_array->size());
    std::string_view* const run_entries =
        default_run_count > 0
            ? static_cast<std::string_view*>(
                  arena.alloc(sizeof(std::string_view) * default_run_count,
                              alignof(std::string_view)))
            : nullptr;
    u32 run_filled = 0;
    for (const toml::node& node : *run_array) {
      const auto entry = node.value<std::string_view>();
      if (!entry.has_value() || entry->empty()) {
        return project_semantic_error(
            bag, bytes, file, filename,
            "[project] default_run entries must be strings", &node);
      }
      for (u32 i = 0; i < run_filled; ++i) {
        if (run_entries[i] == *entry) {
          return project_semantic_error(bag, bytes, file, filename,
                                        "duplicate [project] default_run entry",
                                        &node);
        }
      }
      run_entries[run_filled++] = copy_str(arena, *entry);
    }
    default_run = run_entries;
  }

  return base::make_ok(ProjectManifest{
      .owner = owner.text,
      .name = copy_str(arena, *name),
      .version = version.version,
      .has_version = version.present,
      .license = license.text,
      .packages = packages,
      .package_count = filled,
      .default_run = default_run,
      .default_run_count = default_run_count,
      .has_default_run = has_default_run,
      .document = file == source::UNKNOWN_FILE
                      ? std::optional<diag::Origin>(std::nullopt)
                      : std::optional<diag::Origin>(diag::file_origin(file)),
      .version_origin =
          project_table->find("version") == project_table->end()
              ? std::optional<diag::Origin>(std::nullopt)
              : optional_text_origin(bytes, file,
                                     project_table->find("version")->second,
                                     &spans),
      .packages_origin =
          optional_text_origin(bytes, file, packages_it->second, &spans),
      .default_run_origin =
          has_default_run ? optional_text_origin(bytes, file,
                                                 default_run_it->second, &spans)
                          : std::optional<diag::Origin>(std::nullopt),
  });
}

// Trims ASCII whitespace from both ends; fragments arrive raw from argv.
std::string_view trim_flag(std::string_view text) {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
    text.remove_prefix(1);
  }
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) {
    text.remove_suffix(1);
  }
  return text;
}

base::Result<Dependency, diag::Reported> parse_dependency_flag(
    diag::DiagBag& bag,
    mem::Arena& arena,
    std::string_view fragment,
    std::optional<diag::Origin> origin) {
  constexpr std::string_view FILENAME = "command line";
  std::string_view body = trim_flag(fragment);
  std::string table;
  const usize eq = body.find('=');
  if (eq == std::string_view::npos) {
    // A bare specifier selects the embedded member with no source.
    table = "\"";
    table += std::string(body);
    table += "\" = {}";
  } else {
    std::string_view key = trim_flag(body.substr(0, eq));
    std::string_view value = trim_flag(body.substr(eq + 1));
    if (value.empty()) {
      bag.emit<i18n::Key::PkgDependencyNotASpecifier>(
          DiagCode::ManifestSemanticError, FILENAME, fragment);
      return base::make_err(diag::Reported{});
    }
    // Slashes need quoting for TOML, so a bare key is quoted here
    // rather than at every call site.
    if (key.empty() || key.front() != '"') {
      table = "\"";
      table += std::string(key);
      table += "\" = ";
    } else {
      table = std::string(key);
      table += " = ";
    }
    table += std::string(value);
  }
  toml::parse_result parsed =
      toml::parse("[dependencies]\n" + table + "\n", FILENAME);
  if (!parsed) {
    bag.emit<i18n::Key::PkgDependencyDoesNotParse>(
        DiagCode::ManifestSyntaxError, FILENAME, fragment);
    return base::make_err(diag::Reported{});
  }
  const toml::table& root = parsed.table();
  const auto deps_it = root.find("dependencies");
  if (deps_it == root.end() || !deps_it->second.is_table() ||
      deps_it->second.as_table()->empty()) {
    bag.emit<i18n::Key::PkgDependencyNotASpecifier>(
        DiagCode::ManifestSemanticError, FILENAME, fragment);
    return base::make_err(diag::Reported{});
  }
  const toml::table* const deps = deps_it->second.as_table();
  if (deps->size() != 1) {
    bag.emit<i18n::Key::PkgDependencyTooManyEntries>(
        DiagCode::ManifestSemanticError, FILENAME, fragment);
    return base::make_err(diag::Reported{});
  }
  const auto entry = deps->begin();
  return parse_dependency(bag, std::string_view{}, source::UNKNOWN_FILE,
                          FILENAME, arena, entry->first.str(), entry->second,
                          origin);
}

}  // namespace pkg
