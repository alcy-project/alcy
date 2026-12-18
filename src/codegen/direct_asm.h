// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "fpag/base/numeric.h"

namespace codegen::direct {

// Splits an inline asm template into the instructions it holds: `#`
// starts a comment (as in GAS for both targets), blank lines drop out.
// The caller decides what a line may spell; this only cuts.
inline std::vector<std::string_view> asm_lines(const std::string_view templ) {
  std::vector<std::string_view> lines;
  usize at = 0;
  const usize end = templ.size();
  const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r'; };
  while (at < end) {
    const usize eol = templ.find('\n', at);
    const std::string_view raw = templ.substr(
        at, eol == std::string_view::npos ? std::string_view::npos : eol - at);
    std::string_view line = raw;
    if (const usize hash = line.find('#'); hash != std::string_view::npos) {
      line = line.substr(0, hash);
    }
    while (!line.empty() && space(line.front())) {
      line.remove_prefix(1);
    }
    while (!line.empty() && space(line.back())) {
      line.remove_suffix(1);
    }
    if (!line.empty()) {
      lines.push_back(line);
    }
    if (eol == std::string_view::npos) {
      break;
    }
    at = eol + 1;
  }
  return lines;
}

}  // namespace codegen::direct
