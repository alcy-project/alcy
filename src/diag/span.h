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
};

// Whether `offset` falls inside `span`'s half-open range.
inline bool span_contains(Span span, usize offset) {
  return span.offset <= offset && offset < span.offset + span.length;
}

// Whether `inner` lies entirely within `outer`.
inline bool contains(Span outer, Span inner) {
  return outer.offset <= inner.offset &&
         outer.offset + outer.length >= inner.offset + inner.length;
}

}  // namespace diag
