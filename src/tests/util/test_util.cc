// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "tests/util/test_util.h"

#include <algorithm>
#include <initializer_list>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include "config/build_config.h"
#include "diag/bag.h"
#include "diag/diagnostic.h"
#include "diag/span.h"
#include "doctest/doctest.h"
#include "fpag/debug/logger.h"
#include "fpag/io/temp_dir.h"
#include "fpag/term/console.h"
#include "path/path.h"
#include "pipeline/check.h"
#include "pipeline/pipeline_context.h"
#include "source/source.h"
#include "tests/util/virtual_source.h"

namespace tests {

void init_logger() {
  debug::init_debug_logger();
}

bool is_object_bytes(std::string_view bytes) {
#if BUILD_FLAG(IS_OS_WIN)
  if (bytes.size() < 2) {
    return false;
  }
  const std::string_view machine = bytes.substr(0, 2);
  return machine == "\x64\x86" || machine == "\x4C\x01" ||
         machine == "\x64\xAA";
#elif BUILD_FLAG(IS_OS_APPLE)
  return bytes.size() >= 4 && bytes.compare(0, 4, "\xCF\xFA\xED\xFE") == 0;
#elif BUILD_FLAG(IS_OS_ASMJS)
  // The WebAssembly backend emits a wasm object, which is a module: the
  // same four magic bytes every .wasm file starts with. Falling through
  // to the ELF test below would fail on a correctly emitted object.
  //
  // The length is given explicitly because the magic begins with a NUL,
  // and the `const char*` overload of compare measures its argument with
  // strlen, which would stop at the first byte and compare nothing.
  static constexpr std::string_view WASM_MAGIC(
      "\x00"
      "asm",
      4);
  return bytes.size() >= 4 && bytes.compare(0, 4, WASM_MAGIC) == 0;
#else
  return bytes.size() >= 4 && bytes.compare(0, 4,
                                            "\x7F"
                                            "ELF") == 0;
#endif
}

bool is_bitcode_bytes(std::string_view bytes) {
  if (bytes.size() < 4) {
    return false;
  }
  // LLVM accepts two forms, and writes the second when the module's
  // triple is Darwin: a wrapper header, whose magic is 0x0B17C0DE
  // (little-endian on disk), in front of the raw stream.
  return bytes.compare(0, 4, "BC\xC0\xDE") == 0 ||
         bytes.compare(0, 4, "\xDE\xC0\x17\x0B") == 0;
}

bool has_message(const diag::DiagBag& bag, std::string_view message) {
  bool found = false;
  bag.for_each([&](const diag::Diagnostic& diagnostic) {
    found = found || diagnostic.message == message;
  });
  return found;
}

bool has_suggestion(const diag::DiagBag& bag,
                    std::string_view message,
                    std::string_view suggestion,
                    std::string_view replacement,
                    std::optional<diag::Span> span) {
  bool found = false;
  bag.for_each([&](const diag::Diagnostic& diagnostic) {
    if (diagnostic.message != message || diagnostic.suggestion_count != 1) {
      return;
    }
    const diag::Suggestion& fix = diagnostic.suggestions[0];
    if (fix.message != suggestion || fix.edit_count != 1) {
      return;
    }
    const diag::TextEdit& edit = fix.edits[0];
    if (edit.replacement != replacement ||
        (span.has_value() && edit.span != *span)) {
      return;
    }
    found = true;
  });
  return found;
}

bool write_all(
    DeclaredSources& dir,
    std::initializer_list<std::pair<std::string_view, std::string_view>>
        files) {
  for (const auto& [name, bytes] : files) {
    dir.add(name, bytes);
  }
  return true;
}

bool equals(std::span<const u8> got, std::initializer_list<u8> want) {
  return got.size() == want.size() &&
         std::equal(got.begin(), got.end(), want.begin());
}

void write_file(io::TempDir& dir,
                std::string_view rel,
                std::string_view content) {
  CHECK(dir.write_file(rel, content));
}

base::Result<pipeline::CheckOutcome, diag::Reported> check_project(
    pipeline::PipelineContext& ctx,
    const io::TempDir& dir) {
  base::Result<path::Path, path::PathError> root =
      path::Path::from_native(dir.join("proj"));
  if (root.is_err()) {
    return base::make_err(diag::Reported{});
  }
  const path::Path root_path = std::move(root).unwrap();
  base::Result<source::FileId, source::SourceError> manifest =
      ctx.sources.load(root_path.join("alcy.toml").as_view());
  if (manifest.is_err()) {
    return base::make_err(diag::Reported{});
  }
  return pipeline::check_package(ctx, root_path, std::move(manifest).unwrap(),
                                 "alcy.toml");
}

}  // namespace tests

