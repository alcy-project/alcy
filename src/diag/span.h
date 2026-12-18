// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include "fpag/base/numeric.h"
#include "source/source.h"

namespace diag {

// A half-open byte range [offset, offset + length) within one source file.
// Zero-copy: spans never own bytes, they only locate views into source
// storage owned elsewhere (e.g. memory-mapped files held by SourceManager).
struct Span {
  source::FileId file = source::UNKNOWN_FILE;
  u32 offset = 0;
  u32 length = 0;

  friend bool operator==(const Span&, const Span&) = default;

  // Whether `at` falls inside this half-open range.
  bool contains(usize at) const { return offset <= at && at < offset + length; }

  // Whether `inner` lies entirely within this span.
  bool contains(Span inner) const {
    return offset <= inner.offset &&
           offset + length >= inner.offset + inner.length;
  }
};

}  // namespace diag
