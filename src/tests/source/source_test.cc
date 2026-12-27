// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "source/source.h"

#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "base/hash.h"
#include "config/build_config.h"
#include "doctest/doctest.h"
#include "fpag/base/result.h"
#include "fpag/io/temp_dir.h"

#if BUILD_FLAG(IS_OS_POSIX)
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace source {

TEST_CASE("SourceManager loads files and dedups by path") {
  io::TempDir dir = io::TempDir::create_unique("alcy_source_test_");
  const bool written = dir.write_file("a.al", "let x = 1;\n");
  CHECK(written);
  if (!written) {
    return;
  }

  SourceManager sources;
  base::Result<FileId, SourceError> first = sources.load(dir.join("a.al"));
  CHECK(first.is_ok());
  if (!first.is_ok()) {
    return;
  }
  const FileId id = std::move(first).unwrap();
  const std::optional<std::string_view> bytes = sources.bytes(id);
  const std::optional<std::string_view> name = sources.name(id);
  CHECK(bytes.has_value());
  CHECK(name.has_value());
  if (!bytes.has_value() || !name.has_value()) {
    return;
  }
  CHECK(*bytes == "let x = 1;\n");
  CHECK(*name == dir.join("a.al"));
  CHECK(sources.file_count() == 1);

  // An id that names no loaded file is nullopt, not an empty view.
  CHECK(!sources.bytes(id + 1).has_value());
  CHECK(!sources.name(id + 1).has_value());

  base::Result<FileId, SourceError> second = sources.load(dir.join("a.al"));
  CHECK(second.is_ok());
  if (!second.is_ok()) {
    return;
  }
  CHECK(std::move(second).unwrap() == id);
  CHECK(sources.file_count() == 1);
}

TEST_CASE("SourceManager reports missing files") {
  SourceManager sources;
  base::Result<FileId, SourceError> result =
      sources.load("/nonexistent-dir-xyz/missing.al");
  CHECK(result.is_err());
  if (!result.is_err()) {
    return;
  }
  CHECK(std::move(result).unwrap_err() == SourceError::NotFound);
}

#if BUILD_FLAG(IS_OS_POSIX)
TEST_CASE("SourceManager reports unreadable files") {
  if (::geteuid() == 0) {
    // Root reads past file permissions, so the case cannot be posed.
    return;
  }
  io::TempDir dir = io::TempDir::create_unique("alcy_source_denied_test_");
  const bool written = dir.write_file("denied.al", "let x = 1;\n");
  CHECK(written);
  if (!written) {
    return;
  }
  const std::string path = dir.join("denied.al");
  CHECK(::chmod(path.c_str(), 0) == 0);

  SourceManager sources;
  base::Result<FileId, SourceError> result = sources.load(path);
  CHECK(result.is_err());
  if (!result.is_err()) {
    return;
  }
  CHECK(std::move(result).unwrap_err() == SourceError::OpenFailed);
}
#endif

TEST_CASE("SourceManager loads empty files") {
  io::TempDir dir = io::TempDir::create_unique("alcy_source_empty_test_");
  const bool written = dir.write_file("empty.al", "");
  CHECK(written);
  if (!written) {
    return;
  }

  SourceManager sources;
  base::Result<FileId, SourceError> result = sources.load(dir.join("empty.al"));
  CHECK(result.is_ok());
  if (!result.is_ok()) {
    return;
  }
  // A loaded empty file is known: engaged, with an empty view.
  const std::optional<std::string_view> bytes =
      sources.bytes(std::move(result).unwrap());
  CHECK(bytes.has_value());
  if (!bytes.has_value()) {
    return;
  }
  CHECK(bytes->empty());
}

TEST_CASE("SourceManager digests the bytes it hands out") {
  io::TempDir dir = io::TempDir::create_unique("alcy_source_digest_test_");
  // A byte order mark is the one transformation between the file's
  // bytes and what a reader sees, so the case is posed with one: the
  // digest has to answer for the text, not the signature.
  const bool written = dir.write_file("bom.al", "\xEF\xBB\xBFlet x = 1;\n");
  CHECK(written);
  if (!written) {
    return;
  }

  SourceManager sources;
  base::Result<FileId, SourceError> loaded = sources.load(dir.join("bom.al"));
  CHECK(loaded.is_ok());
  if (!loaded.is_ok()) {
    return;
  }
  const FileId id = std::move(loaded).unwrap();
  CHECK(sources.digest(id) == base::hash128(sources.bytes(id).value_or("")));
  // A loaded empty file maps nothing; its digest is still a real one,
  // so zero can keep naming an id the manager does not know.
  CHECK(sources.digest(id) != base::Digest128{});
  CHECK(sources.digest(id + 1) == base::Digest128{});

  base::Result<FileId, SourceError> again = sources.load(dir.join("bom.al"));
  CHECK(again.is_ok());
  if (!again.is_ok()) {
    return;
  }
  CHECK(std::move(again).unwrap() == id);
  CHECK(sources.digest(id) == base::hash128(sources.bytes(id).value_or("")));
}

TEST_CASE("SourceManager digests virtual sources") {
  SourceManager sources;
  const FileId id = sources.add_virtual("driver.al", "fn main() {}\n");
  CHECK(sources.digest(id) == base::hash128("fn main() {}\n"));
  // The same name again is the entry it already has, digest included.
  CHECK(sources.add_virtual("driver.al", "fn main() {}\n") == id);
  CHECK(sources.file_count() == 1);
  CHECK(sources.digest(id) == base::hash128("fn main() {}\n"));
}

#if BUILD_FLAG(IS_OS_POSIX)
TEST_CASE("SourceManager refuses a non-regular file") {
  // A device reports no size and cannot be mapped, so loading one as
  // empty would check a program out as nothing.
  SourceManager sources;
  base::Result<FileId, SourceError> device = sources.load("/dev/null");
  CHECK(device.is_err());
  if (device.is_err()) {
    CHECK(std::move(device).unwrap_err() == SourceError::NotRegular);
  }
}

TEST_CASE("SourceManager refuses a directory as not regular") {
  // A directory opens but cannot be mapped, and the mapping fault would
  // read as a reading problem rather than what it is: the path is no
  // file at all.
  SourceManager sources;
  base::Result<FileId, SourceError> directory = sources.load("/tmp");
  CHECK(directory.is_err());
  if (directory.is_err()) {
    CHECK(std::move(directory).unwrap_err() == SourceError::NotRegular);
  }
}
#endif

}  // namespace source
