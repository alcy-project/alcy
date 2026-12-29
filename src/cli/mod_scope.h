// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <algorithm>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "diag/bag.h"
#include "diag/builder.h"
#include "i18n/messages.h"
#include "path/path.h"
#include "pipeline/diag_code.h"
#include "source/source.h"
#include "text/suggest.h"

namespace cli {

// True when `name`, a loaded file's name in any spelling a run produces
// (root-relative or absolute), is the module `mod`'s own file or a file
// nested under it: the name reads `[prefix/]mod` and then ends as
// `<mod>.al` or opens the rest of a nested module's path.
inline bool file_in_module(std::string_view name, std::string_view mod) {
  usize start = 0;
  while (true) {
    if (name.size() - start >= mod.size() &&
        name.compare(start, mod.size(), mod) == 0) {
      const usize after = start + mod.size();
      if (after < name.size() && name[after] == '/') {
        return true;
      }
      if (name.size() - after == path::SOURCE_EXTENSION.size() &&
          name.compare(after, path::SOURCE_EXTENSION.size(),
                       path::SOURCE_EXTENSION) == 0) {
        return true;
      }
    }
    const usize slash = name.find('/', start);
    if (slash == std::string_view::npos) {
      return false;
    }
    start = slash + 1;
  }
}

// True when `path`, a module's path as `[modules]` spells it, is the
// named module or one nested under it.
inline bool module_in_scope(std::string_view path, std::string_view mod) {
  return path == mod || (path.size() > mod.size() && path.starts_with(mod) &&
                         path[mod.size()] == '/');
}

// The module paths the run loaded under `root`: each source file's
// root-relative name minus its extension. The set a `--mod` scope is
// read against; files outside the root - staged standard-library
// sources, the manifest - are not the package's modules.
inline std::vector<std::string> package_modules(
    const source::SourceManager& sources,
    std::string_view root) {
  std::vector<std::string> modules;
  const std::string prefix(root);
  const bool rooted = !prefix.empty() && prefix != ".";
  for (u32 id = 0; id < sources.file_count(); ++id) {
    const std::optional<std::string_view> name =
        sources.name(source::FileId{id});
    if (!name.has_value() || !path::has_source_extension(*name)) {
      continue;
    }
    std::string_view relative = *name;
    if (rooted) {
      if (relative.size() < prefix.size() ||
          relative.substr(0, prefix.size()) != prefix) {
        continue;
      }
      relative = relative.substr(prefix.size());
      while (!relative.empty() && relative.front() == '/') {
        relative.remove_prefix(1);
      }
    }
    if (relative.empty()) {
      continue;
    }
    modules.emplace_back(
        relative.substr(0, relative.size() - path::SOURCE_EXTENSION.size()));
  }
  return modules;
}

// Refuses every `--mod` that names no module of the package: a name
// nothing matches would otherwise narrow the report into silence, a
// failure with no visible reason or a pass with no report. A miss is an
// error with the closest module's name beside it. False when one was
// refused, so the run stops rather than reports a scope it does not
// have.
inline bool validate_mods(diag::DiagBag& bag,
                          const std::vector<std::string>& modules,
                          std::span<const std::string> mods) {
  if (mods.empty()) {
    return true;
  }
  const std::vector<std::string_view> candidates(modules.begin(),
                                                 modules.end());
  bool known_all = true;
  for (const std::string& mod : mods) {
    const bool known = std::any_of(
        modules.begin(), modules.end(),
        [&mod](const std::string& path) { return module_in_scope(path, mod); });
    if (known) {
      continue;
    }
    known_all = false;
    diag::DiagnosticBuilder builder = bag.build<i18n::Key::CliModUnknownModule>(
        pipeline::DiagCode::InvalidModuleSelection, mod);
    if (const std::optional<std::string_view> candidate =
            text::best_match(mod, candidates)) {
      builder.note<i18n::Key::LintDidYouMean>(*candidate);
    }
    (void)builder.emit();
  }
  return known_all;
}

// Drops every diagnostic whose primary span sits outside the named
// modules, keeping the module and everything nested under it - the way
// a subtree reads. Call once the analysis is done and the scope's names
// are known to exist: the bag's indices are renumbered by the
// compaction, and the error and warning counts follow what stays, so a
// scoped run's verdict is the scoped one.
inline void filter_bag_to_modules(diag::DiagBag& bag,
                                  const source::SourceManager& sources,
                                  std::span<const std::string> mods) {
  if (mods.empty()) {
    return;
  }
  bag.retain([&](const diag::Diagnostic& diagnostic) {
    const std::optional<diag::Span> span = diagnostic.primary_text_span();
    if (!span.has_value()) {
      return false;
    }
    const std::optional<std::string_view> name = sources.name(span->file);
    if (!name.has_value()) {
      return false;
    }
    for (const std::string& mod : mods) {
      if (file_in_module(*name, mod)) {
        return true;
      }
    }
    return false;
  });
}

}  // namespace cli
