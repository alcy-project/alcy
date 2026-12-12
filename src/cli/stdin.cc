// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "cli/stdin.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "fpag/base/numeric.h"
#include "fpag/io/io_util.h"

namespace cli {

base::Result<std::string, std::string_view> read_stdin() {
  std::string text;
  // Doubling until the end: a program is not known to be small, and one
  // read cannot say how much is left.
  constexpr usize CHUNK = static_cast<usize>(64) * 1024;
  std::vector<char> buffer(CHUNK);
  while (true) {
    const isize got = io::read(io::STDIN_FD, buffer.data(), buffer.size());
    if (got < 0) {
      return base::make_err(std::string_view("cannot read standard input"));
    }
    if (got == 0) {
      return base::make_ok(std::move(text));
    }
    text.append(buffer.data(), static_cast<usize>(got));
  }
}

}  // namespace cli
