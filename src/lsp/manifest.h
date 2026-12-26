// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "lsp/document.h"
#include "text/json.h"

namespace lsp {

// Whether an editor URI names a file the manifest tooling answers for:
// an `alcy.toml`, or a `.toml` under the package's own `.alcy`
// configuration. Every other URI belongs to the source analysis.
bool manifest_document(std::string_view uri);

// The diagnostics the manifest parsers report for the document's
// bytes. The parsers are the compiler's own, so what the editor shows
// is what `alcy check` would say about the same bytes. A package
// manifest on disk also asks the selection the compiler runs - an
// include entry that matches no file, a file nothing selected - and
// reports the findings whose subject is the manifest itself here. The
// open documents name the buffers whose files the selection may count:
// an include entry whose file exists only as an unsaved buffer is not
// an error yet.
text::JsonValue manifest_diagnostics(const Document& document,
                                     const DocumentStore& documents);

// The completions the manifest's key surface offers at the position:
// the tables a document accepts, the keys a table takes, and the
// values an enumerable key accepts.
text::JsonValue manifest_completion(const Document& document,
                                    Position position);

// The documentation of the key or table under the position, when
// there is one.
std::optional<std::string> manifest_hover(const Document& document,
                                          Position position);

}  // namespace lsp
