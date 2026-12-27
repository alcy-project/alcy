// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <string>
#include <string_view>

#include "cli/logger.h"
#include "diag/render.h"
#include "fpag/base/numeric.h"
#include "pipeline/build.h"

namespace cli {

// What a build announces while it works: one begin line, and for a
// project one dim line per member that actually reached the compiler.
// Standard error only: the result line on standard output and --json's
// single document stay exactly what they were. A member the build cache
// answered from is not announced, so a fully cached project prints two
// lines and nothing else. A multi-configuration run announces the run
// once and lets each configuration's unit line carry its own progress,
// so it passes `announce_begin = false` and keeps the member lines.
class BuildProgress {
 public:
  BuildProgress(const Logger& err,
                bool enabled,
                const diag::RenderOptions& options,
                bool announce_begin = true) noexcept
      : err_(err),
        enabled_(enabled),
        options_(options),
        announce_begin_(announce_begin) {}

  BuildProgress(const BuildProgress&) = delete;
  BuildProgress& operator=(const BuildProgress&) = delete;

  void begin(std::string_view name, usize count, bool project) const;
  void member_done(std::string_view member, u64 duration_ns, bool cached) const;
  void member_failed(std::string_view member, u64 duration_ns) const;

  // What the callbacks recorded, for the receipt a failed build still
  // owes: which member failed, and how many members finished before it.
  usize done() const { return done_; }
  std::string_view name() const { return name_; }
  std::string_view failed_member() const { return failed_; }

 private:
  const Logger& err_;
  bool enabled_;
  diag::RenderOptions options_;
  bool announce_begin_;
  mutable usize done_ = 0;
  mutable std::string name_;
  mutable std::string failed_;
};

// The plain-callback shape the pipeline accepts, handing it this
// progress object as the context.
pipeline::BuildProgressObserver build_progress_observer(
    const BuildProgress& progress);

}  // namespace cli
