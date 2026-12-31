// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <optional>
#include <span>
#include <string_view>

#include "diag/bag.h"
#include "diag/origin.h"
#include "fpag/base/result.h"
#include "fpag/mem/arena.h"
#include "opt/options.h"
#include "source/source.h"

namespace pkg {

// Build profiles for the goal package. The file is optional; absent
// means the built-in profiles and nothing else.
constexpr std::string_view PROFILE_FILE_NAME = "profile.toml";

// What a panic does before it ends the program: write its message, or
// also walk the frame chain and name the frames it finds. Both abort;
// the language has no unwinding either way.
enum class OnPanic : u8 { Abort, Backtrace };

// The two spellings the `on-panic` key accepts; nothing for another.
std::optional<OnPanic> on_panic_from_name(std::string_view name);
std::string_view on_panic_name(OnPanic behavior);

// The backends a profile can name. `Auto` picks the best available backend
// for the target, output kind, and optimization setting; the other two
// request a family that may fall back when the target or output kind
// cannot use it.
enum class ProfileBackend : u8 { Auto, Llvm, Direct };

std::optional<ProfileBackend> profile_backend_from_name(std::string_view name);
std::string_view profile_backend_name(ProfileBackend backend);

// The two spellings a boolean profile key takes on the command line.
enum class OnOff : u8 { On, Off };

std::optional<OnOff> on_off_from_name(std::string_view name);

// How much debug information a build's objects carry: none, the line
// tables a statement-level debugger needs, or the full type and
// variable detail. `line` is what a stack trace, a sanitizer report
// and stepping at statement granularity need; `full` adds the rest.
enum class DebugInfoLevel : u8 { Off, Line, Full };

// The spellings the `debug-info` key accepts; nothing for another.
std::optional<DebugInfoLevel> debug_info_from_name(std::string_view name);
std::string_view debug_info_name(DebugInfoLevel level);

// The sanitizers `--sanitize` may name, as a bitmask one invocation
// carries. This is a command-line selection, never a profile key: a
// sanitized build is a different program, not a different tuning.
enum Sanitizer : u8 {
  SanitizerNone = 0,
  SanitizeAddress = 1,
  // The undefined-behavior checks: raw-pointer reads and writes trap
  // on a null or misaligned address. They need no runtime, only the
  // instrumenting pass.
  SanitizeUndefined = 2,
};

// One sanitizer spelling, or nothing for another.
std::optional<u8> sanitizer_from_name(std::string_view name);

// One profile table's keys. A key that is unset keeps whatever the
// profile it belongs to already had: the built-in value for `debug` and
// `release`, the baseline for a profile the file defines.
struct ProfileSettings {
  std::optional<opt::OptLevel> opt_level = std::nullopt;
  std::optional<OnPanic> on_panic = std::nullopt;
  std::optional<bool> overflow_checks = std::nullopt;
  std::optional<DebugInfoLevel> debug_info = std::nullopt;
  std::optional<bool> asserts = std::nullopt;
  std::optional<ProfileBackend> backend = std::nullopt;
  // Keys of an `[<profile>.opt]` table, in file order.
  std::span<const opt::OptOverride> opt_overrides;
};

// One named table. The name is copied out of the parse's buffers, so it
// outlives the file bytes.
struct ProfileTable {
  std::string_view name;
  ProfileSettings settings;
  std::optional<diag::Origin> origin = std::nullopt;
};

// The tables a `.alcy/profile.toml` declared, in file order.
struct Profiles {
  std::span<const ProfileTable> tables;
};

// Parses `.alcy/profile.toml` bytes. Unknown keys and mistyped known
// keys are both errors.
base::Result<Profiles, diag::Reported> parse_profile(std::string_view bytes,
                                                     std::string_view filename,
                                                     source::FileId file,
                                                     diag::DiagBag& bag,
                                                     mem::Arena& arena);

}  // namespace pkg
