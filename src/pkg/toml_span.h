// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <string_view>
#include <vector>

#include "diag/span.h"
#include "source/source.h"
#include "toml++/impl/key.hpp"
#include "toml++/impl/node.hpp"
#include "toml++/impl/source_region.hpp"

namespace pkg {

// The line table of one TOML document: the byte offset every line starts
// at and the position the last column walk stopped at. A parse computes
// many spans over one document, and each span's line and column would
// otherwise re-walk the file from the first byte, which turns a manifest
// with many entries on one line into a quadratic number of scalar
// decodes. Built once per parse, it answers a region in the length of
// its own line, and a continued walk on the same line in the steps past
// the last question.
class TomlSpanCache {
 public:
  TomlSpanCache(std::string_view bytes, source::FileId file);

  diag::Span span(const toml::source_region& region) const;

 private:
  u32 line_start(u32 line) const;
  u32 line_end(u32 line) const;
  u32 offset_of(u32 line, u32 column) const;

  std::string_view bytes_;
  source::FileId file_;
  std::vector<u32> line_starts_;
  std::vector<u32> line_ends_;
  struct Memo {
    u32 line = 0;
    u32 column = 0;
    u32 offset = 0;
    bool valid = false;
  };
  mutable Memo memo_;
};

// Converts a toml++ source region to a byte span without conflating columns
// and bytes. LF, CRLF, lone CR, and invalid UTF-8 advance deterministically.
// A parse that computes many spans builds a TomlSpanCache and passes it;
// without one, every call walks the document from the first byte.
diag::Span toml_span(std::string_view bytes,
                     source::FileId file,
                     const toml::source_region& region,
                     const TomlSpanCache* cache = nullptr);

// Finds a key within its key/value syntax and falls back to the value's region
// when the spelling cannot be identified unambiguously.
diag::Span toml_key_span(std::string_view bytes,
                         source::FileId file,
                         const toml::key& key,
                         const toml::node& node,
                         const TomlSpanCache* cache = nullptr);

}  // namespace pkg
