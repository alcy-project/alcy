// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

#include "base/hash.h"
#include "fpag/base/limits.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/io/memory_mapped_file.h"

namespace source {

// Identity of a source file, minted solely by SourceManager. Every other
// module treats it as an opaque key (notably diag::Span, which locates
// views into the files owned here).
using FileId = u32;
constexpr FileId UNKNOWN_FILE = U32_MAX;

enum class SourceError : u8 {
  // No file exists at the path.
  NotFound,
  // A file exists, but it could not be read.
  OpenFailed,
  // The file was opened, but its bytes could not be mapped.
  MapFailed,
  // The path is not a regular file: a pipe or a device reports no size
  // and cannot be mapped, so reading it needs a stream the sources do
  // not have.
  NotRegular,
};

// Owns loaded source files. Files are memory-mapped; a virtual source is
// held in memory under a name of the caller's choosing. Either way the
// manager owns the bytes, so a caller may hand over a buffer that dies
// immediately.
//
// This is the impure shell: filesystem access lives here so compiler
// passes only ever see views and ids.
class SourceManager {
 public:
  SourceManager() = default;
  ~SourceManager() = default;

  SourceManager(const SourceManager&) = delete;
  SourceManager& operator=(const SourceManager&) = delete;
  SourceManager(SourceManager&&) noexcept = default;
  SourceManager& operator=(SourceManager&&) noexcept = default;

  // Loads a file, or returns the existing id when already loaded.
  base::Result<FileId, SourceError> load(std::string_view path);

  // Adds a source that has no file behind it. `name` is what diagnostics
  // and module naming see, and need not be a path: it may be a bare
  // filename, an editor buffer name, or anything else that identifies
  // the text. An id already handed out for the same name is returned
  // unchanged, and `bytes` then has to agree, so a caller that adds a
  // name twice gets the first content rather than two ids for one name.
  FileId add_virtual(std::string_view name, std::string_view bytes);

  // Checked accessors: std::nullopt means `id` does not name a loaded
  // file, which keeps an unknown id distinguishable from a loaded file
  // whose content (or name) happens to be empty.
  std::optional<std::string_view> bytes(FileId id) const;
  // Release every held mapping. A writer cannot truncate a file while a
  // mapped section of it survives, which is what replacing the file's
  // contents needs on Windows: the reader's share mode admits the open
  // but does not lift that. Every caller must treat all ids it still
  // holds as stale afterwards; the data the contexts that read through
  // them need is already in hand.
  void reset();

  std::optional<std::string_view> name(FileId id) const;
  // The digest of the bytes `bytes(id)` returns, computed once as the
  // file entered the manager. A zero digest names an unknown id: no
  // loaded source hashes to one, so it stays distinguishable from a
  // real digest of empty content.
  base::Digest128 digest(FileId id) const;
  // True when the source is memory-mapped rather than held in memory.
  bool is_mapped(FileId id) const;
  usize file_count() const { return entries_.size(); }

 private:
  struct Entry {
    io::MemoryMappedFile mapping;
    // The name as the caller gave it: a path for a mapped file, an
    // arbitrary label for a virtual one.
    std::string path;
    // Index into `virtuals_`, or NO_VIRTUAL for a mapped file.
    u32 virtual_index = NO_VIRTUAL;
    // The digest of what `bytes` returns for this entry.
    base::Digest128 digest;
  };

  static constexpr u32 NO_VIRTUAL = U32_MAX;

  // A deque, not a vector: a view into a `std::string` the manager hands
  // out has to survive the next load, and adding an entry would otherwise
  // move every string already there. A short name is stored inside the
  // string object rather than on the heap, so a reallocating container
  // would invalidate the view outright.
  std::deque<Entry> entries_;
  // Likewise: the bytes of a virtual source are handed out as a view.
  std::deque<std::string> virtuals_;
  // The name of every entry, by the id it was given. Both load and
  // add_virtual asked whether a name was already known by walking every
  // entry, so a package paid its own files again for each one. The hash
  // takes a view, so a lookup copies nothing.
  struct NameHash {
    using is_transparent = void;
    usize operator()(std::string_view name) const {
      return std::hash<std::string_view>{}(name);
    }
  };
  std::unordered_map<std::string, FileId, NameHash, std::equal_to<>> by_name_;
};

}  // namespace source
