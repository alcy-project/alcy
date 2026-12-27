// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pipeline/clean.h"

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diag/bag.h"
#include "fpag/io/io_util.h"
#include "i18n/messages.h"
#include "path/path.h"
#include "pipeline/artifact.h"
#include "pipeline/diag_code.h"
#include "pipeline/pipeline_context.h"
#include "pkg/manifest.h"
#include "source/source.h"

namespace pipeline {

namespace {

// Whether the directory exists and holds anything. A listing that
// cannot be opened reads as absence: a clean that finds nothing to
// remove has nothing to say about why.
bool directory_exists(std::string_view path) {
  std::vector<std::pair<std::string, bool>> entries;
  return io::list_directory(std::string(path), entries);
}

// The bytes a directory tree holds, walked before a removal names its
// size. A file that cannot be read contributes nothing: the removal
// below is the step that reports failures.
u64 tree_bytes(const std::string& path) {
  std::vector<std::pair<std::string, bool>> entries;
  if (!io::list_directory(path, entries)) {
    return 0;
  }
  u64 total = 0;
  for (const auto& [name, is_directory] : entries) {
    std::string full = path;
    full += '/';
    full += name;
    if (is_directory) {
      total += tree_bytes(full);
      continue;
    }
    const isize size = io::file_size(full);
    if (size > 0) {
      total += static_cast<u64>(size);
    }
  }
  return total;
}

// Removes a directory tree, deepest entries first. The first failure
// answers false; the caller reports the path it stopped at.
bool remove_tree(const std::string& path, std::string* failed_at) {
  std::vector<std::pair<std::string, bool>> entries;
  if (io::list_directory(path, entries)) {
    for (const auto& [name, is_directory] : entries) {
      std::string full = path;
      full += '/';
      full += name;
      if (is_directory) {
        if (!remove_tree(full, failed_at)) {
          return false;
        }
        continue;
      }
      if (!io::remove_file(full)) {
        *failed_at = full;
        return false;
      }
    }
  }
  if (!io::remove_directory(path)) {
    *failed_at = path;
    return false;
  }
  return true;
}

// The directories one triple's member artifacts live in, spelled under
// the project's out/. A triple that never built contributes nothing.
std::optional<std::string> member_directory(const path::Path& project_root,
                                            const std::string& triple,
                                            std::string_view member) {
  const path::Path dir =
      project_root.join(path::DEFAULT_OUT_DIR).join(triple).join(member);
  if (!directory_exists(dir.as_view())) {
    return std::nullopt;
  }
  return std::string(dir.as_view());
}

}  // namespace

base::Result<CleanResult, diag::Reported> clean_output(
    PipelineContext& ctx,
    std::string_view dir,
    bool cache_only,
    std::span<const std::string> targets,
    bool dry_run) {
  base::Result<ManifestProbe, diag::Reported> probe =
      require_package_manifest(ctx, dir, false);
  if (probe.is_err()) {
    return base::make_err(diag::Reported{});
  }
  const ManifestProbe found = std::move(probe).unwrap();
  const path::Path& root = found.root;

  // What the directory is decides what its builds wrote. A project owns
  // the one out/ its members share; a member cleans its own out/ and
  // its directory under the project's; a standalone package cleans its
  // own.
  std::vector<std::string> paths;
  const std::optional<std::string_view> manifest_bytes =
      ctx.sources.bytes(found.manifest);
  const bool project =
      manifest_bytes.has_value() &&
      pkg::probe_manifest_kind(*manifest_bytes) == pkg::ManifestKind::Project;
  const path::Path out_dir = root.join(path::DEFAULT_OUT_DIR);
  std::optional<EnclosingProject> enclosing;
  bool member = false;
  if (!project) {
    enclosing = find_enclosing_project(ctx, root);
    if (!enclosing.has_value() && ctx.bag.has_errors()) {
      return base::make_err(diag::Reported{});
    }
    member = enclosing.has_value() &&
             project_lists_member(enclosing->manifest, enclosing->member);
  }

  const auto add = [&paths](std::optional<std::string> found_path) {
    if (found_path.has_value()) {
      paths.push_back(std::move(*found_path));
    }
  };

  if (cache_only) {
    // The cache is the one shared directory, so a member's cache clean
    // is the project's: the entries it stores into are the ones the
    // project's out/ holds.
    const path::Path cache_dir =
        (member && enclosing.has_value()
             ? enclosing->root.join(path::DEFAULT_OUT_DIR)
             : out_dir)
            .join(".cache");
    add(directory_exists(cache_dir.as_view())
            ? std::optional(std::string(cache_dir.as_view()))
            : std::nullopt);
  } else if (project || !member) {
    if (targets.empty()) {
      // The whole out/: every artifact, the cache, and the test
      // executables with it.
      add(directory_exists(out_dir.as_view())
              ? std::optional(std::string(out_dir.as_view()))
              : std::nullopt);
    } else {
      // A named triple's directory, with everything under it. The
      // cache is not target-scoped, so it stays.
      for (const std::string& triple : targets) {
        const path::Path dir = out_dir.join(triple);
        add(directory_exists(dir.as_view())
                ? std::optional(std::string(dir.as_view()))
                : std::nullopt);
      }
    }
  } else {
    // A member's own out/ holds what its standalone builds wrote; the
    // project's holds the artifacts its builds of this member wrote, one
    // directory per triple.
    add(directory_exists(out_dir.as_view())
            ? std::optional(std::string(out_dir.as_view()))
            : std::nullopt);
    const path::Path project_out = enclosing->root.join(path::DEFAULT_OUT_DIR);
    if (targets.empty()) {
      std::vector<std::pair<std::string, bool>> triples;
      if (io::list_directory(std::string(project_out.as_view()), triples)) {
        for (const auto& [triple, is_directory] : triples) {
          if (is_directory && triple != ".cache") {
            add(member_directory(enclosing->root, triple, enclosing->member));
          }
        }
      }
    } else {
      for (const std::string& triple : targets) {
        add(member_directory(enclosing->root, triple, enclosing->member));
      }
    }
  }

  CleanResult result;
  for (std::string& path : paths) {
    const u64 bytes = tree_bytes(path);
    if (!dry_run) {
      std::string failed_at;
      if (!remove_tree(path, &failed_at)) {
        (void)ctx.bag.emit<i18n::Key::PipelineCleanFailed>(DiagCode::IoError,
                                                           path, failed_at);
        return base::make_err(diag::Reported{});
      }
    }
    result.paths.push_back(CleanPath{std::move(path), bytes});
    result.bytes += bytes;
  }
  return base::make_ok(std::move(result));
}

}  // namespace pipeline
