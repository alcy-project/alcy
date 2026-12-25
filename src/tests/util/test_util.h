// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <initializer_list>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include "diag/span.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"

namespace diag {

class DiagBag;
struct Reported;

}  // namespace diag

namespace io {

class TempDir;

}  // namespace io

namespace pipeline {

struct PipelineContext;
struct CheckOutcome;

}  // namespace pipeline

namespace tests {

class DeclaredSources;

// Wires up fpag's debug logger, which is what reports a failed internal
// check. Test output goes through doctest and the cli, so the test
// binary has no logger of its own.
void init_logger();

// True when `bytes` starts with the platform's relocatable-object
// magic: ELF on Linux, 64-bit Mach-O on Apple systems, COFF on
// Windows. A named output keeps its mode rather than its extension,
// so this is what tells an object from an executable wearing its name.
bool is_object_bytes(std::string_view bytes);

// True when `bytes` starts with LLVM's bitcode magic: `BC` followed by
// the two bytes that keep it from being any file that opens with those
// letters.
bool is_bitcode_bytes(std::string_view bytes);

// Whether the bag holds a diagnostic with exactly this text.
bool has_message(const diag::DiagBag& bag, std::string_view message);

// Whether the bag holds `message` with one quick-fix suggestion
// worded `suggestion` whose single edit replaces `span` (when given)
// with `replacement`.
bool has_suggestion(const diag::DiagBag& bag,
                    std::string_view message,
                    std::string_view suggestion,
                    std::string_view replacement,
                    std::optional<diag::Span> span = std::nullopt);

// Declares every (name, bytes) pair into the virtual directory.
bool write_all(
    DeclaredSources& dir,
    std::initializer_list<std::pair<std::string_view, std::string_view>> files);

// Whether two byte runs are the same bytes.
bool equals(std::span<const u8> got, std::initializer_list<u8> want);

// Writes one file into a scratch directory, failing the case when the
// write does not land.
void write_file(io::TempDir& dir,
                std::string_view rel,
                std::string_view content);

// Checks the package under the scratch directory's `proj` entry.
base::Result<pipeline::CheckOutcome, diag::Reported> check_project(
    pipeline::PipelineContext& ctx,
    const io::TempDir& dir);

}  // namespace tests
