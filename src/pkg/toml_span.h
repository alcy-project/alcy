// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <string_view>

#include "diag/span.h"
#include "source/source.h"
#include "toml++/impl/key.hpp"
#include "toml++/impl/node.hpp"
#include "toml++/impl/source_region.hpp"

namespace pkg {

// Converts a toml++ source region to a byte span without conflating columns
// and bytes. LF, CRLF, lone CR, and invalid UTF-8 advance deterministically.
diag::Span toml_span(std::string_view bytes,
                     source::FileId file,
                     const toml::source_region& region);

// Finds a key within its key/value syntax and falls back to the value's region
// when the spelling cannot be identified unambiguously.
diag::Span toml_key_span(std::string_view bytes,
                         source::FileId file,
                         const toml::key& key,
                         const toml::node& node);

}  // namespace pkg
