// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "analyzer/fmt.h"

#include <string>

namespace analyzer {

FmtTemplate parse_format_string(const std::string& bytes) {
  FmtTemplate result;
  std::string literal;
  auto flush = [&]() {
    if (!literal.empty()) {
      result.pieces.push_back(FmtPiece{false, literal, 0});
      literal.clear();
    }
  };
  for (usize i = 0; i < bytes.size();) {
    if (bytes[i] == '{') {
      if (i + 1 >= bytes.size()) {
        result.error = FmtError::UnclosedBrace;
        result.error_pos = i;
        return result;
      }
      if (bytes[i + 1] == '{') {
        literal.push_back('{');
        i += 2;
        continue;
      }
      if (bytes[i + 1] != '}') {
        // `{:.Nf}`: the fixed-point fractional digits of a float
        // argument. The `f` names the conversion explicitly and is
        // optional: `{:.N}` is the same piece, and the analyzer warns
        // in favor of the explicit spelling.
        if (bytes[i + 1] != ':' || i + 2 >= bytes.size() ||
            bytes[i + 2] != '.') {
          result.error = FmtError::Specifier;
          result.error_pos = i;
          return result;
        }
        usize j = i + 3;
        u32 value = 0;
        u32 count = 0;
        while (j < bytes.size() && bytes[j] >= '0' && bytes[j] <= '9') {
          value = value * 10 + static_cast<u32>(bytes[j] - '0');
          ++count;
          ++j;
        }
        bool explicit_float = false;
        if (count > 0 && j < bytes.size() && bytes[j] == 'f') {
          explicit_float = true;
          ++j;
        }
        if (count == 0 || value > FMT_MAX_PRECISION || j >= bytes.size() ||
            bytes[j] != '}') {
          result.error = FmtError::Specifier;
          result.error_pos = i;
          return result;
        }
        flush();
        result.pieces.push_back(FmtPiece{true,
                                         {},
                                         result.placeholders++,
                                         static_cast<u8>(value),
                                         explicit_float});
        i = j + 1;
        continue;
      }
      flush();
      result.pieces.push_back(FmtPiece{true, {}, result.placeholders++});
      i += 2;
      continue;
    }
    if (bytes[i] == '}') {
      if (i + 1 < bytes.size() && bytes[i + 1] == '}') {
        literal.push_back('}');
        i += 2;
        continue;
      }
      result.error = FmtError::UnmatchedBrace;
      result.error_pos = i;
      return result;
    }
    literal.push_back(bytes[i]);
    ++i;
  }
  flush();
  return result;
}

}  // namespace analyzer
