// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "source/source.h"

#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "base/hash.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/io/file_handle.h"
#include "fpag/io/io_util.h"
#include "fpag/io/memory_mapped_file.h"

namespace source {

namespace {

// A UTF-8 byte order mark is an encoding signature, not text: a source
// that opens with one is the same program without it. Every reader gets
// the bytes after the three-byte sign, so a leading token starts at
// offset zero and the line and column arithmetic agrees with what an
// editor shows.
std::string_view without_bom(std::string_view bytes) {
  if (bytes.size() >= 3 && static_cast<u8>(bytes[0]) == 0xEF &&
      static_cast<u8>(bytes[1]) == 0xBB && static_cast<u8>(bytes[2]) == 0xBF) {
    return bytes.substr(3);
  }
  return bytes;
}

}  // namespace

base::Result<FileId, SourceError> SourceManager::load(std::string_view path) {
  const auto known = by_name_.find(path);
  if (known != by_name_.end()) {
    return base::make_ok(known->second);
  }

  // Copy first: FileHandle::open requires a null-terminated path, which
  // only the owned copy guarantees.
  Entry entry;
  entry.path = std::string(path);

  io::FileHandle handle;
  if (!handle.open(entry.path, io::FileAccess::Read)) {
    // The handle cannot say why it failed, so the path is asked: an
    // absent file is a different answer from one that cannot be read.
    return base::make_err(io::is_file(entry.path) ? SourceError::OpenFailed
                                                  : SourceError::NotFound);
  }

  // A pipe, a device, or a directory is not a regular file: the first
  // two report no size and cannot be mapped, and a directory opens but
  // fails the mapping in a way that would read as a mapping fault
  // rather than what it is. Ask what the path is before mapping.
  if (!io::is_file(entry.path)) {
    return base::make_err(SourceError::NotRegular);
  }
  const usize size = handle.get_size();
  if (size > 0 && !entry.mapping.map(handle, 0, size)) {
    return base::make_err(SourceError::MapFailed);
  }
  entries_.push_back(std::move(entry));
  const FileId id = static_cast<FileId>(entries_.size() - 1);
  // The digest reads through `bytes`, so it covers exactly the view
  // every consumer sees - the BOM-stripped text - and not the raw map.
  entries_.back().digest =
      base::hash128(bytes(id).value_or(std::string_view{}));
  by_name_.emplace(entries_.back().path, id);
  return base::make_ok(id);
}

FileId SourceManager::add_virtual(std::string_view name,
                                  std::string_view bytes) {
  // One id per name, matching load(): two ids for one name would let a
  // caller see two different contents under a single label.
  const auto known = by_name_.find(name);
  if (known != by_name_.end()) {
    return known->second;
  }
  virtuals_.emplace_back(bytes);
  Entry entry;
  entry.path = std::string(name);
  entry.virtual_index = static_cast<u32>(virtuals_.size() - 1);
  entries_.push_back(std::move(entry));
  const FileId id = static_cast<FileId>(entries_.size() - 1);
  // `bytes` here is the parameter, so the accessor is named through
  // `this`: the digest covers the same view the accessor hands out.
  entries_.back().digest =
      base::hash128(this->bytes(id).value_or(std::string_view{}));
  by_name_.emplace(entries_.back().path, id);
  return id;
}

std::optional<std::string_view> SourceManager::bytes(FileId id) const {
  if (id >= entries_.size()) {
    return std::nullopt;
  }
  const Entry& entry = entries_[id];
  if (entry.virtual_index != NO_VIRTUAL) {
    return without_bom(std::string_view{virtuals_[entry.virtual_index]});
  }
  if (!entry.mapping.is_mapped()) {
    // A loaded file of zero bytes maps nothing; it is still known.
    return std::string_view{};
  }
  return without_bom(
      std::string_view{reinterpret_cast<const char*>(entry.mapping.data()),
                       entry.mapping.size()});
}

void SourceManager::reset() {
  entries_.clear();
  by_name_.clear();
  virtuals_.clear();
}

std::optional<std::string_view> SourceManager::name(FileId id) const {
  if (id >= entries_.size()) {
    return std::nullopt;
  }
  return entries_[id].path;
}

base::Digest128 SourceManager::digest(FileId id) const {
  if (id >= entries_.size()) {
    return base::Digest128{};
  }
  return entries_[id].digest;
}

bool SourceManager::is_mapped(FileId id) const {
  if (id >= entries_.size()) {
    return false;
  }
  return entries_[id].virtual_index == NO_VIRTUAL;
}

}  // namespace source
