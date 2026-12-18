// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <string>

#include "diag/bag.h"
#include "diag/diagnostic.h"
#include "diag/render.h"
#include "fpag/base/numeric.h"
#include "i18n/language.h"

namespace source {
class SourceManager;
}  // namespace source

namespace diag {

[[nodiscard]] std::string dropped_diagnostics_note(u32 dropped,
                                                   i18n::Language language);

// Appends the version 2 diagnostic object shared by the CLI and playground.
void append_diagnostic_json(std::string& out,
                            const Diagnostic& diagnostic,
                            const source::SourceManager* sources,
                            const RenderOptions& options = {},
                            LineIndex* lines = nullptr);

// Appends the whole version 2 array, including the dropped note and an
// optional command-level failure.
void append_diagnostics_json(std::string& out,
                             const DiagBag* bag,
                             const source::SourceManager* sources,
                             i18n::Language language,
                             const Diagnostic* extra = nullptr,
                             const RenderOptions& options = {},
                             LineIndex* lines = nullptr);

}  // namespace diag
