// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pipeline/config_lookup.h"

#include <optional>
#include <string_view>
#include <utility>

#include "diag/bag.h"
#include "i18n/messages.h"
#include "path/path.h"
#include "pipeline/diag_code.h"
#include "pipeline/pipeline_context.h"
#include "pkg/config.h"
#include "source/source.h"

namespace pipeline {

base::Result<std::optional<source::FileId>, diag::Reported> load_config_file(
    PipelineContext& ctx,
    const path::Path& root,
    std::string_view name) {
  path::Path dir = root;
  while (true) {
    const path::Path path = dir.join(pkg::CONFIG_DIR_NAME).join(name);
    base::Result<source::FileId, source::SourceError> file =
        ctx.sources.load(path.as_view());
    if (file.is_ok()) {
      return base::make_ok(
          std::optional<source::FileId>{std::move(file).unwrap()});
    }
    if (std::move(file).unwrap_err() != source::SourceError::NotFound) {
      const u32 index = ctx.bag.emit<i18n::Key::PipelineCannotRead>(
          DiagCode::IoError, path.as_view());
      (void)index;
      return base::make_err(diag::Reported{});
    }
    const path::Path parent = dir.parent();
    if (parent == dir) {
      break;
    }
    dir = parent;
  }
  return base::make_ok(std::optional<source::FileId>{});
}

}  // namespace pipeline
