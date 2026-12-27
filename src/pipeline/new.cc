// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pipeline/new.h"

#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "fmt/format.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/io/file_handle.h"
#include "fpag/io/io_util.h"
#include "i18n/messages.h"
#include "path/path.h"
#include "pipeline/artifact.h"
#include "pipeline/diag_code.h"
#include "pipeline/pipeline_context.h"
#include "pipeline/templates.h"
#include "pipeline/vcs.h"
#include "pkg/config.h"
#include "pkg/manifest.h"
#include "pkg/profile.h"
#include "pkg/toolchain.h"

namespace pipeline {

namespace {

constexpr std::string_view LINT_FILE_NAME = "lint.toml";

bool write_text_file(std::string_view path,
                     std::string_view content,
                     const char* mode) {
  // Copy first: fopen requires a null-terminated path, which only an owned
  // copy guarantees.
  const std::string owned(path);
  std::FILE* file = std::fopen(owned.c_str(), mode);
  if (file == nullptr) {
    return false;
  }
  const usize written = std::fwrite(content.data(), 1, content.size(), file);
  std::fclose(file);
  return written == content.size();
}

bool write_text_file(std::string_view path, std::string_view content) {
  return write_text_file(path, content, "wb");
}

bool append_text_file(std::string_view path, std::string_view content) {
  return write_text_file(path, content, "ab");
}

// Reads a text file whole; empty means it could not be read.
std::string read_text_file(std::string_view path) {
  std::string out;
  (void)io::try_read_file(std::string(path), out);
  return out;
}

// Whether any line of an existing .gitignore already ignores the output
// directory at its root, under any spelling of that entry.
bool ignores_output(std::string_view content) {
  constexpr std::string_view ENTRIES[] = {"/out/", "out/", "/out", "out"};
  usize start = 0;
  while (start <= content.size()) {
    const usize end = content.find('\n', start);
    std::string_view line = content.substr(start, end == std::string_view::npos
                                                      ? std::string_view::npos
                                                      : end - start);
    while (!line.empty() && (line.front() == ' ' || line.front() == '\t' ||
                             line.front() == '\r')) {
      line.remove_prefix(1);
    }
    while (!line.empty() &&
           (line.back() == ' ' || line.back() == '\t' || line.back() == '\r')) {
      line.remove_suffix(1);
    }
    for (const std::string_view entry : ENTRIES) {
      if (line == entry) {
        return true;
      }
    }
    if (end == std::string_view::npos) {
      break;
    }
    start = end + 1;
  }
  return false;
}

struct IgnorePlan {
  IgnoreFile outcome = IgnoreFile::NotWritten;
  std::string existing;
};

// Decides what a scaffold does about .gitignore before anything is
// written, so an existing file that cannot be appended to refuses the
// scaffold while the directory is still untouched.
bool plan_ignore_file(const path::Path& ignore_path, IgnorePlan& plan) {
  io::FileHandle probe;
  if (!probe.open(ignore_path.c_str(), io::FileAccess::Read)) {
    plan.outcome = IgnoreFile::Created;
    return true;
  }
  plan.existing = read_text_file(ignore_path.as_view());
  if (ignores_output(plan.existing)) {
    plan.outcome = IgnoreFile::AlreadyIgnored;
    return true;
  }
  const std::string owned(ignore_path.as_view());
  std::FILE* file = std::fopen(owned.c_str(), "ab");
  if (file == nullptr) {
    return false;
  }
  std::fclose(file);
  plan.outcome = IgnoreFile::Appended;
  return true;
}

// Carries out an IgnorePlan: create the file, append the template to
// it, or leave it exactly as it is.
bool apply_ignore_plan(const path::Path& ignore_path, const IgnorePlan& plan) {
  switch (plan.outcome) {
    case IgnoreFile::Created:
      return write_text_file(ignore_path.as_view(), gitignore_template());
    case IgnoreFile::Appended: {
      std::string addition;
      if (!plan.existing.empty() && plan.existing.back() != '\n') {
        addition += '\n';
      }
      addition += gitignore_template();
      return append_text_file(ignore_path.as_view(), addition);
    }
    case IgnoreFile::AlreadyIgnored:
    case IgnoreFile::NotWritten: return true;
  }
  return true;
}

// Last canonical segment, for package naming. Empty for roots and ".".
std::string_view dir_basename(std::string_view dir) {
  if (dir.empty() || dir == "." || dir == "..") {
    return {};
  }
  const usize slash = dir.rfind(path::DEFAULT_PATH_SEPARATOR);
  if (slash == std::string_view::npos) {
    return dir;
  }
  return dir.substr(slash + 1);
}

// The process's own directory, absolute. Empty when it cannot be read.
std::string current_dir_path() {
  return io::current_working_directory();
}

// Inserts `member` into the `packages` array of a project manifest,
// preserving everything else. Strings and comments are skipped while
// the array's end is found, so brackets in either do not end it.
// False when the array cannot be found.
bool insert_project_member(std::string_view text,
                           std::string_view member,
                           std::string* out) {
  constexpr std::string_view KEY = "packages";
  const usize project = text.find("[project]");
  const usize key = text.find(KEY);
  if (project == std::string_view::npos || key == std::string_view::npos ||
      key < project) {
    return false;
  }
  usize at = key + KEY.size();
  while (at < text.size() && (text[at] == ' ' || text[at] == '\t')) {
    ++at;
  }
  if (at >= text.size() || text[at] != '=') {
    return false;
  }
  ++at;
  while (at < text.size() && (text[at] == ' ' || text[at] == '\t')) {
    ++at;
  }
  if (at >= text.size() || text[at] != '[') {
    return false;
  }
  const usize open = at;
  usize close = open + 1;
  i32 depth = 1;
  bool in_string = false;
  bool in_comment = false;
  char quote = 0;
  for (; close < text.size(); ++close) {
    const char c = text[close];
    if (in_comment) {
      if (c == '\n') {
        in_comment = false;
      }
      continue;
    }
    if (in_string) {
      if (c == quote) {
        in_string = false;
      }
      continue;
    }
    if (c == '"' || c == '\'') {
      in_string = true;
      quote = c;
      continue;
    }
    if (c == '#') {
      in_comment = true;
      continue;
    }
    if (c == '[') {
      ++depth;
    } else if (c == ']') {
      --depth;
      if (depth == 0) {
        break;
      }
    }
  }
  if (close >= text.size()) {
    return false;
  }

  const std::string_view inner = text.substr(open + 1, close - open - 1);
  const std::string quoted = "\"" + std::string(member) + "\"";
  std::string edited(text);
  if (inner.find_first_not_of(" \t\r\n") == std::string_view::npos) {
    edited.insert(open + 1, quoted);
  } else {
    usize last = close;
    while (last > open + 1) {
      const char c = text[last - 1];
      if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
        --last;
        continue;
      }
      break;
    }
    if (text[last - 1] == ',') {
      if (inner.find('\n') != std::string_view::npos) {
        const usize line = text.rfind('\n', last - 1);
        const usize line_start = line == std::string_view::npos ? 0 : line + 1;
        usize indent = line_start;
        while (indent < text.size() &&
               (text[indent] == ' ' || text[indent] == '\t')) {
          ++indent;
        }
        edited.insert(
            last,
            "\n" + std::string(text.substr(line_start, indent - line_start)) +
                quoted + ",");
      } else {
        edited.insert(last, " " + quoted + ",");
      }
    } else {
      edited.insert(last, ", " + quoted);
    }
  }
  *out = std::move(edited);
  return true;
}

// Whether the project may take the member: no listed path equals it,
// and no other member is addressed by its name. Checked
// before any file is written, so a refusal leaves nothing behind.
bool project_accepts_member(PipelineContext& ctx,
                            const EnclosingProject& project,
                            std::string_view member) {
  const std::string spelling = project_spelling(project.manifest);
  for (u32 i = 0; i < project.manifest.package_count; ++i) {
    const std::string_view listed = project.manifest.packages[i];
    if (listed == member) {
      const u32 index =
          ctx.bag.emit<i18n::Key::PipelineProjectAlreadyHasMember>(
              DiagCode::IoError, spelling, member);
      (void)index;
      return false;
    }
    if (pkg::project_member_name(listed) == pkg::project_member_name(member)) {
      const u32 index = ctx.bag.emit<i18n::Key::PipelineProjectHasMemberNamed>(
          DiagCode::IoError, spelling, pkg::project_member_name(member));
      (void)index;
      return false;
    }
  }
  return true;
}

// Adds the member to the project manifest.
bool append_member(PipelineContext& ctx,
                   const EnclosingProject& project,
                   std::string_view member) {
  const path::Path manifest_path = project.root.join(pkg::MANIFEST_FILE_NAME);
  const std::string bytes = read_text_file(manifest_path.as_view());
  std::string edited;
  if (bytes.empty() || !insert_project_member(bytes, member, &edited) ||
      !write_text_file(manifest_path.as_view(), edited)) {
    const u32 index =
        ctx.bag.emit<i18n::Key::PipelineCannotUpdateProjectManifest>(
            DiagCode::IoError, member, manifest_path.as_view());
    (void)index;
    return false;
  }
  return true;
}

// Writes alcy.toml and main.al for a validated package directory, and
// refuses to overwrite existing package files. A member writes no
// ignore file: the project root's build output is the project's, and its
// `.gitignore` names it.
std::string render_template(std::string_view text,
                            std::string_view name,
                            std::string_view owner,
                            std::string_view rules) {
  struct Replacement {
    std::string_view key;
    std::string_view value;
  };
  const Replacement replacements[] = {
      {"{{NAME}}", name}, {"{{OWNER}}", owner}, {"{{RULES}}", rules}};
  std::string out(text);
  for (const Replacement& item : replacements) {
    usize at = 0;
    while ((at = out.find(item.key, at)) != std::string::npos) {
      out.replace(at, item.key.size(), item.value);
      at += item.value.size();
    }
  }
  return out;
}

// Writes the .alcy/ files `--full` adds. A file that is already
// there is the user's: it is kept as it is, and the count comes back
// so the result can say so.
bool write_dot_alcy_files(PipelineContext& ctx,
                          const path::Path& package_dir,
                          std::string_view lint_rules,
                          u32& kept_existing) {
  const path::Path config = package_dir.join(pkg::CONFIG_DIR_NAME);
  struct File {
    std::string_view name;
    std::string_view text;
  };
  const std::string lint = render_template(lint_template(), "", "", lint_rules);
  const File entries[] = {
      {pkg::TOOLCHAIN_FILE_NAME, toolchain_template()},
      {pkg::PROFILE_FILE_NAME, profile_template()},
      {LINT_FILE_NAME, lint},
  };
  kept_existing = 0;
  if (ensure_directories(ctx, config.as_view()).is_err()) {
    return false;
  }
  for (const File& entry : entries) {
    const path::Path target = config.join(entry.name);
    io::FileHandle probe;
    if (probe.open(target.c_str(), io::FileAccess::Read)) {
      ++kept_existing;
      continue;
    }
    if (!write_text_file(target.as_view(), entry.text)) {
      return false;
    }
  }
  return true;
}

// Writes alcy.toml and main.al for a validated package directory, and
// refuses to overwrite them. An existing .gitignore is appended to
// instead (see plan_ignore_file). A member writes no ignore file
// and no .alcy/: the project root owns both.
bool write_package_files(PipelineContext& ctx,
                         const path::Path& package_dir,
                         std::string_view name,
                         Vcs vcs,
                         bool in_project,
                         bool full,
                         std::string_view lint_rules,
                         IgnoreFile& ignore_outcome,
                         u32& kept_config) {
  const path::Path manifest_path = package_dir.join(pkg::MANIFEST_FILE_NAME);
  const path::Path main_path = package_dir.join("main.al");
  const path::Path ignore_path = package_dir.join(".gitignore");
  const bool writes_ignore = vcs == Vcs::Git && !in_project;
  const bool writes_config = full && !in_project;
  ignore_outcome = IgnoreFile::NotWritten;
  kept_config = 0;
  for (const path::Path& path : {manifest_path, main_path}) {
    io::FileHandle probe;
    if (probe.open(path.c_str(), io::FileAccess::Read)) {
      const u32 index = ctx.bag.emit<i18n::Key::PipelinePathExists>(
          DiagCode::IoError, path.as_view());
      (void)index;
      return false;
    }
  }
  IgnorePlan ignore_plan;
  if (writes_ignore && !plan_ignore_file(ignore_path, ignore_plan)) {
    const u32 index = ctx.bag.emit<i18n::Key::PipelineCannotCreatePackageFiles>(
        DiagCode::IoError, package_dir.as_view());
    (void)index;
    return false;
  }
  ignore_outcome = ignore_plan.outcome;

  std::string_view source;
  if (in_project) {
    source = full ? project_member_full_template() : project_member_template();
  } else {
    source = full ? package_full_template() : package_template();
  }
  const std::string manifest = render_template(source, name, "", "");

  if (ensure_directories(ctx, package_dir.as_view()).is_err()) {
    return false;
  }
  if (!write_text_file(manifest_path.as_view(), manifest) ||
      !write_text_file(main_path.as_view(), main_template()) ||
      !apply_ignore_plan(ignore_path, ignore_plan)) {
    const u32 index = ctx.bag.emit<i18n::Key::PipelineCannotCreatePackageFiles>(
        DiagCode::IoError, package_dir.as_view());
    (void)index;
    return false;
  }
  if (writes_config &&
      !write_dot_alcy_files(ctx, package_dir, lint_rules, kept_config)) {
    const u32 index = ctx.bag.emit<i18n::Key::PipelineCannotCreatePackageFiles>(
        DiagCode::IoError, package_dir.as_view());
    (void)index;
    return false;
  }
  return true;
}

// Writes alcy.toml and .gitignore for a project. The project owns the
// build output its members share, so `/out/` is ignored here.
bool write_project_files(PipelineContext& ctx,
                         const path::Path& project_dir,
                         std::string_view owner,
                         std::string_view name,
                         Vcs vcs,
                         bool full,
                         std::string_view lint_rules,
                         IgnoreFile& ignore_outcome,
                         u32& kept_config) {
  const path::Path manifest_path = project_dir.join(pkg::MANIFEST_FILE_NAME);
  const path::Path ignore_path = project_dir.join(".gitignore");
  const bool writes_ignore = vcs == Vcs::Git;
  ignore_outcome = IgnoreFile::NotWritten;
  kept_config = 0;
  {
    io::FileHandle probe;
    if (probe.open(manifest_path.c_str(), io::FileAccess::Read)) {
      const u32 index = ctx.bag.emit<i18n::Key::PipelinePathExists>(
          DiagCode::IoError, manifest_path.as_view());
      (void)index;
      return false;
    }
  }
  IgnorePlan ignore_plan;
  if (writes_ignore && !plan_ignore_file(ignore_path, ignore_plan)) {
    const u32 index = ctx.bag.emit<i18n::Key::PipelineCannotCreateProjectFiles>(
        DiagCode::IoError, project_dir.as_view());
    (void)index;
    return false;
  }
  ignore_outcome = ignore_plan.outcome;

  const std::string manifest = render_template(
      full ? project_full_template() : project_template(), name, owner, "");

  if (ensure_directories(ctx, project_dir.as_view()).is_err()) {
    return false;
  }
  if (!write_text_file(manifest_path.as_view(), manifest) ||
      !apply_ignore_plan(ignore_path, ignore_plan)) {
    const u32 index = ctx.bag.emit<i18n::Key::PipelineCannotCreateProjectFiles>(
        DiagCode::IoError, project_dir.as_view());
    (void)index;
    return false;
  }
  if (full &&
      !write_dot_alcy_files(ctx, project_dir, lint_rules, kept_config)) {
    const u32 index = ctx.bag.emit<i18n::Key::PipelineCannotCreateProjectFiles>(
        DiagCode::IoError, project_dir.as_view());
    (void)index;
    return false;
  }
  return true;
}

// Splits a `--project` value into owner and name; either `<name>` or
// `<owner>/<name>`, each segment a package name.
bool parse_project_spec(PipelineContext& ctx,
                        std::string_view spec,
                        std::string* owner,
                        std::string* name) {
  usize slash = spec.find('/');
  std::string_view owner_part;
  std::string_view name_part = spec;
  if (slash != std::string_view::npos) {
    owner_part = spec.substr(0, slash);
    name_part = spec.substr(slash + 1);
    if (owner_part.empty() || name_part.find('/') != std::string_view::npos) {
      const u32 index = ctx.bag.emit<i18n::Key::PipelineInvalidProjectName>(
          DiagCode::IoError, spec);
      (void)index;
      return false;
    }
  }
  if (!valid_package_name(name_part) ||
      (!owner_part.empty() && !valid_package_name(owner_part))) {
    const u32 index = ctx.bag.emit<i18n::Key::PipelineInvalidProjectName>(
        DiagCode::IoError, spec);
    (void)index;
    return false;
  }
  *owner = std::string(owner_part);
  *name = std::string(name_part);
  return true;
}

}  // namespace

bool valid_package_name(std::string_view name) {
  if (name.empty()) {
    return false;
  }
  for (const char c : name) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '_' || c == '-';
    if (!ok) {
      return false;
    }
  }
  return true;
}

NewResult create_new_package(PipelineContext& ctx,
                             std::string_view input,
                             Vcs vcs,
                             bool full,
                             std::string_view lint_rules) {
  base::Result<path::Path, path::PathError> root =
      path::Path::from_native(input);
  if (root.is_err()) {
    const u32 index = ctx.bag.emit<i18n::Key::PipelineCannotCreatePackage>(
        DiagCode::IoError, input);
    (void)index;
    return base::make_err(0);
  }
  const path::Path package_dir = std::move(root).unwrap();
  const std::string_view name = dir_basename(package_dir.as_view());
  if (!valid_package_name(name)) {
    const u32 index = ctx.bag.emit<i18n::Key::PipelineInvalidPackageName>(
        DiagCode::IoError, input);
    (void)index;
    return base::make_err(0);
  }

  const std::optional<EnclosingProject> project =
      find_enclosing_project(ctx, package_dir);
  if (!project.has_value() && ctx.bag.has_errors()) {
    return base::make_err(0);
  }
  std::string spelling;
  if (project.has_value()) {
    spelling = project_spelling(project->manifest);
    if (!project_accepts_member(ctx, *project, project->member)) {
      return base::make_err(0);
    }
  }
  IgnoreFile ignore_file = IgnoreFile::NotWritten;
  u32 kept_config = 0;
  if (!write_package_files(ctx, package_dir, name, vcs, project.has_value(),
                           full, lint_rules, ignore_file, kept_config)) {
    return base::make_err(0);
  }
  if (project.has_value() && !append_member(ctx, *project, project->member)) {
    return base::make_err(0);
  }
  return base::make_ok(TemplateResult{.name = std::string(name),
                                      .project = std::move(spelling),
                                      .ignore_file = ignore_file,
                                      .kept_config_files = kept_config});
}

NewResult init_package(PipelineContext& ctx,
                       std::string_view input,
                       Vcs vcs,
                       bool full,
                       std::string_view lint_rules) {
  base::Result<path::Path, path::PathError> root =
      path::Path::from_native(input);
  if (root.is_err()) {
    const u32 index = ctx.bag.emit<i18n::Key::PipelineCannotInitPackage>(
        DiagCode::IoError, input);
    (void)index;
    return base::make_err(0);
  }
  path::Path package_dir = std::move(root).unwrap();
  std::string_view name = dir_basename(package_dir.as_view());
  if (name.empty()) {
    // "." has no basename; the process's own directory names the
    // package and anchors the walk to the project above it.
    const std::string here = current_dir_path();
    base::Result<path::Path, path::PathError> cwd =
        path::Path::from_native(here);
    if (cwd.is_ok()) {
      package_dir = std::move(cwd).unwrap();
      name = dir_basename(package_dir.as_view());
    }
  }
  if (!valid_package_name(name)) {
    const u32 index = ctx.bag.emit<i18n::Key::PipelineCannotDerivePackageName>(
        DiagCode::IoError, input);
    (void)index;
    return base::make_err(0);
  }

  const std::optional<EnclosingProject> project =
      find_enclosing_project(ctx, package_dir);
  if (!project.has_value() && ctx.bag.has_errors()) {
    return base::make_err(0);
  }
  std::string spelling;
  if (project.has_value()) {
    spelling = project_spelling(project->manifest);
    if (!project_accepts_member(ctx, *project, project->member)) {
      return base::make_err(0);
    }
  }
  IgnoreFile ignore_file = IgnoreFile::NotWritten;
  u32 kept_config = 0;
  if (!write_package_files(ctx, package_dir, name, vcs, project.has_value(),
                           full, lint_rules, ignore_file, kept_config)) {
    return base::make_err(0);
  }
  if (project.has_value() && !append_member(ctx, *project, project->member)) {
    return base::make_err(0);
  }
  return base::make_ok(TemplateResult{.name = std::string(name),
                                      .project = std::move(spelling),
                                      .ignore_file = ignore_file,
                                      .kept_config_files = kept_config});
}

NewResult create_new_project(PipelineContext& ctx,
                             std::string_view input,
                             std::string_view spec,
                             Vcs vcs,
                             bool full,
                             std::string_view lint_rules) {
  std::string owner;
  std::string name;
  if (!parse_project_spec(ctx, spec, &owner, &name)) {
    return base::make_err(0);
  }
  // `new --project tools` makes ./tools; a named target overrides that.
  const std::string_view dir =
      (input.empty() || input == ".") ? std::string_view(name) : input;
  base::Result<path::Path, path::PathError> root = path::Path::from_native(dir);
  if (root.is_err()) {
    const u32 index = ctx.bag.emit<i18n::Key::PipelineCannotCreateProject>(
        DiagCode::IoError, input);
    (void)index;
    return base::make_err(0);
  }
  IgnoreFile ignore_file = IgnoreFile::NotWritten;
  u32 kept_config = 0;
  if (!write_project_files(ctx, std::move(root).unwrap(), owner, name, vcs,
                           full, lint_rules, ignore_file, kept_config)) {
    return base::make_err(0);
  }
  return base::make_ok(TemplateResult{.name = std::move(name),
                                      .project = {},
                                      .ignore_file = ignore_file,
                                      .kept_config_files = kept_config});
}

NewResult init_project(PipelineContext& ctx,
                       std::string_view input,
                       std::string_view spec,
                       Vcs vcs,
                       bool full,
                       std::string_view lint_rules) {
  std::string owner;
  std::string name;
  if (!parse_project_spec(ctx, spec, &owner, &name)) {
    return base::make_err(0);
  }
  base::Result<path::Path, path::PathError> root =
      path::Path::from_native(input);
  if (root.is_err()) {
    const u32 index = ctx.bag.emit<i18n::Key::PipelineCannotCreateProject>(
        DiagCode::IoError, input);
    (void)index;
    return base::make_err(0);
  }
  IgnoreFile ignore_file = IgnoreFile::NotWritten;
  u32 kept_config = 0;
  if (!write_project_files(ctx, std::move(root).unwrap(), owner, name, vcs,
                           full, lint_rules, ignore_file, kept_config)) {
    return base::make_err(0);
  }
  return base::make_ok(TemplateResult{.name = std::move(name),
                                      .project = {},
                                      .ignore_file = ignore_file,
                                      .kept_config_files = kept_config});
}

}  // namespace pipeline
