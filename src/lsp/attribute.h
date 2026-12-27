// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "lsp/document.h"
#include "pipeline/pipeline_context.h"
#include "text/json.h"

namespace lsp {

// Whether the cursor sits inside an `#[...]` attribute the buffer is
// still spelling: the nearest unclosed `#[` to the left has no `]`
// between it and the cursor.
bool in_attribute(std::string_view text, usize offset);

// The completions the attribute's own surface offers at the position:
// the attribute names, the gate's descriptor keys and their values, the
// lint rule ids an `allow` takes, and the settings `layout` and
// `inline` accept. Nothing when the cursor is not in an attribute, so
// the caller falls through to the source completion.
text::JsonValue attribute_completion(const Document& document,
                                     Position position);

// The documentation of the attribute under the position, or the verdict
// a `when` gate reaches on this build: which target the analysis was
// built for and whether the gated item is part of it.
std::optional<std::string> attribute_hover(
    const Document& document,
    const pipeline::PipelineContext& context,
    Position position);

}  // namespace lsp
