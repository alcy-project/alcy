// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <span>
#include <string>
#include <string_view>

#include "diag/bag.h"
#include "source/source.h"

namespace cli {

// Drops every diagnostic whose primary span sits outside the named
// modules. A module's file is its [modules] path with `.al` appended, so
// the match reads the loaded file's name and accepts the spellings a
// run produces for it - root-relative or absolute, either ending in the
// module's own path. Call once the analysis is done: the bag's indices
// are renumbered by the compaction, and the error and warning counts
// follow what stays, so a scoped run's verdict is the scoped one.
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
      std::string file = mod;
      file += ".al";
      if (name->size() >= file.size() &&
          name->compare(name->size() - file.size(), file.size(), file) == 0) {
        const bool bounded =
            name->size() == file.size() ||
            name->data()[name->size() - file.size() - 1] == '/';
        if (bounded) {
          return true;
        }
      }
    }
    return false;
  });
}

}  // namespace cli
