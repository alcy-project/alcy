// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "fpag/base/numeric.h"
#include "fpag/base/result.h"

namespace path {

// File paths stored as file names or package directories canonically use
// '/' on every platform (valid on Windows file APIs too), keeping the
// spelling a path has in a diagnostic the same one another tool sees.
// Never branch this per platform: mixing native separators reintroduces
// mismatched spellings and invalid TOML escapes.
constexpr char DEFAULT_PATH_SEPARATOR = '/';
// Folded into DEFAULT_PATH_SEPARATOR on Windows; a valid filename character on
// POSIX, so it is only ever treated as a separator under IS_OS_WIN.
constexpr char WINDOWS_PATH_SEPARATOR = '\\';

constexpr std::string_view SOURCE_EXTENSION = ".al";
constexpr std::string_view DEFAULT_OUT_DIR = "out";

// The suffix an executable file name carries on this host: ".exe" on
// Windows, nothing elsewhere.
std::string_view executable_suffix();

// The separator between entries of the host's executable search list:
// ':' on POSIX hosts, ';' on Windows.
char path_list_separator();

// The entries of a search list as written, in order. An empty entry is
// kept: what it names is the caller's policy, not the spelling's.
std::vector<std::string_view> path_list_entries(std::string_view list);

// Whether `name` ends in the source extension. One definition, because
// "what a source file is called" decides which positional targets are
// files, which walked entries are sources, and what a module name comes
// from - and three answers to that is three places to change.
inline bool has_source_extension(std::string_view name) {
  return name.size() > SOURCE_EXTENSION.size() &&
         name.compare(name.size() - SOURCE_EXTENSION.size(),
                      SOURCE_EXTENSION.size(), SOURCE_EXTENSION) == 0;
}

// Whether `ch` separates segments in a spelling this host reads: '/'
// everywhere, '\\' only where the host's own APIs read it as one -
// elsewhere a backslash is an ordinary filename byte, and splitting on
// it would invent segments the spelling never named.
bool is_separator(char ch);

// The index of the last separator in `name` under is_separator, or
// std::string_view::npos when it holds none.
usize last_separator(std::string_view name);

enum class PathError : u8 { ContainsNul };

// Canonical path value type. The canonical form is established once at
// construction, so joining, comparing, or serializing paths can never
// produce a non-canonical spelling. Backed by a plain std::string: paths
// only flow through build setup, never hot paths.
class Path {
 public:
  // Folds native separators and lexically normalizes (duplicate separators,
  // "." and resolvable ".." segments, trailing slashes). Symlinks are not
  // resolved. Empty input normalizes to ".". Fails only on embedded NUL
  // bytes, which OS APIs cannot represent.
  static base::Result<Path, PathError> from_native(std::string_view path);

  // Appends `child` (which may itself hold separators) and normalizes.
  // An absolute-looking child does not reset the base: it is appended like
  // any other spelling.
  Path join(std::string_view child) const;

  // Path without its last segment. The parent of a bare name is ".";
  // roots and "." are their own parents.
  Path parent() const;

  bool is_absolute() const;

  std::string_view as_view() const { return value_; }
  const char* c_str() const { return value_.c_str(); }

  bool operator==(const Path& other) const { return value_ == other.value_; }
  bool operator==(std::string_view other) const { return as_view() == other; }
  bool operator!=(const Path& other) const { return !(*this == other); }
  bool operator!=(std::string_view other) const { return !(*this == other); }
  bool operator<(const Path& other) const { return value_ < other.value_; }

 private:
  explicit Path(std::string value) noexcept : value_(std::move(value)) {}

  std::string value_;
};

bool operator==(std::string_view lhs, const Path& rhs);

}  // namespace path
