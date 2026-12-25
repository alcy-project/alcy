// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <span>
#include <vector>

#include "ast/ast.h"
#include "path/path.h"
#include "source/source.h"

namespace pipeline {

// One file after lexing, parsing, and desugaring: the items the parser
// produced, and the canonical path a diagnostic names it by. The items
// are the run arena's, which outlives this.
struct ParsedFile {
  source::FileId id = source::UNKNOWN_FILE;
  path::Path path;
  std::span<const ast::ItemIdx> items;
};

// The files one parse admitted, addressable by id. File ids are dense,
// so a lookup is an index rather than a search; a file that was never an
// input is absent.
struct ParsedFiles {
  static constexpr u32 NOT_PARSED = ~u32{0};

  std::vector<ParsedFile> files;
  // One entry per id the source manager has handed out: an index into
  // `files`, or NOT_PARSED.
  std::vector<u32> by_id;

  const ParsedFile* find(source::FileId id) const {
    if (id >= by_id.size() || by_id[id] == NOT_PARSED) {
      return nullptr;
    }
    return &files[by_id[id]];
  }
};

}  // namespace pipeline
