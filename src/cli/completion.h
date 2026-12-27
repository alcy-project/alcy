// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "fpag/arg/command.h"

namespace cli {

// The candidates a partial command line asks for. `words` is the command
// line without the program name, the incomplete last word included: the
// walk descends into the subcommand the complete words name, then
// offers the subcommands, flags, and choice values the position calls
// for, each filtered by the partial. `profiles` answers the
// `--profile` flag's values, which only a manifest can know; it is
// called once, and only when the position asks for a profile.
std::vector<std::string> completion_candidates(
    const arg::Command& root,
    std::span<const std::string> words,
    const std::function<std::vector<std::string>()>& profiles);

// The script one shell sources to drive the completions: a thin
// registration that asks `alcy __complete` for candidates and hands
// them to the shell. `shell` is bash, zsh, fish, or powershell.
std::string completion_script(std::string_view shell);

// Whether `shell` names a shell the completion covers.
bool known_completion_shell(std::string_view shell);

}  // namespace cli
