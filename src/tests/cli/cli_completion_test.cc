// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <string>
#include <string_view>
#include <vector>

#include "cli/completion.h"
#include "cli/parse_args.h"
#include "doctest/doctest.h"
#include "fpag/arg/command.h"
#include "fpag/arg/parser.h"

namespace cli {

namespace {

const arg::Command& root_command() {
  static const arg::Parser parser = build_parser();
  return parser.root_command();
}

// Splits the way a shell hands a partial command line over: a trailing
// space (or an empty line) completes an empty word.
std::vector<std::string> candidates(std::string_view line) {
  std::vector<std::string> words;
  usize start = 0;
  while (start <= line.size()) {
    const usize end = line.find(' ', start);
    const usize length =
        end == std::string_view::npos ? line.size() - start : end - start;
    words.emplace_back(line.substr(start, length));
    if (end == std::string_view::npos) {
      break;
    }
    start = end + 1;
  }
  return completion_candidates(root_command(), words, nullptr);
}

bool contains(const std::vector<std::string>& candidates,
              std::string_view name) {
  for (const std::string& candidate : candidates) {
    if (candidate == name) {
      return true;
    }
  }
  return false;
}

}  // namespace

TEST_CASE("Candidates name the verbs at the command position") {
  const std::vector<std::string> empty = candidates("");
  CHECK(contains(empty, "build"));
  CHECK(contains(empty, "check"));
  const std::vector<std::string> prefix = candidates("ch");
  CHECK(contains(prefix, "check"));
  CHECK(!contains(prefix, "compile"));
  CHECK(!contains(prefix, "build"));
}

TEST_CASE("Candidates name the flags and their choice values") {
  const std::vector<std::string> flags = candidates("build --");
  CHECK(contains(flags, "--release"));
  CHECK(contains(flags, "--color"));
  CHECK(contains(flags, "--jobs"));
  const std::vector<std::string> narrowed = candidates("build --col");
  CHECK(contains(narrowed, "--color"));
  CHECK(!contains(narrowed, "--release"));
  const std::vector<std::string> values = candidates("build --color ");
  CHECK(contains(values, "auto"));
  CHECK(contains(values, "always"));
  CHECK(contains(values, "never"));
  const std::vector<std::string> attached = candidates("build --color=a");
  CHECK(contains(attached, "always"));
  CHECK(!contains(attached, "never"));
}

TEST_CASE("Candidates leave a leaf verb's position to the shell's files") {
  CHECK(candidates("build ").empty());
  CHECK(candidates("compile ").empty());
}

TEST_CASE("Every script registers the verbs and delegates to __complete") {
  for (const std::string_view shell : {"bash", "zsh", "fish", "powershell"}) {
    const std::string script = completion_script(shell);
    INFO(shell);
    // The scripts are thin: they register a completer and hand the
    // partial line to the engine, which is where the verb tree lives.
    CHECK(script.find("__complete") != std::string::npos);
    CHECK(script.find("alcy") != std::string::npos);
    CHECK(known_completion_shell(shell));
  }
  CHECK(!known_completion_shell("tcsh"));
  CHECK(!known_completion_shell(""));
}

}  // namespace cli
