// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "cli/completion.h"

#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "fpag/base/numeric.h"

namespace cli {

namespace {

// The flags a command scope answers: its own, and the root's, which
// every subcommand inherits. The root's come first, so a duplicate name
// resolves to the root's spelling.
std::vector<const arg::Arg*> visible_flags(const arg::Command& root,
                                           const arg::Command& command) {
  std::vector<const arg::Arg*> flags;
  for (const arg::Arg& argument : root.args()) {
    flags.push_back(&argument);
  }
  if (&command != &root) {
    for (const arg::Arg& argument : command.args()) {
      flags.push_back(&argument);
    }
  }
  return flags;
}

const arg::Arg* flag_named(const std::vector<const arg::Arg*>& flags,
                           std::string_view name) {
  for (const arg::Arg* flag : flags) {
    if (flag->long_name() == name) {
      return flag;
    }
  }
  return nullptr;
}

// The value candidates one flag offers: its declared choices, or, for a
// flag whose values only a manifest knows, the callback's answer. An
// empty return leaves the file completion to the shell's fallback.
std::vector<std::string> flag_value_candidates(
    const arg::Arg& flag,
    const std::function<std::vector<std::string>()>& profiles) {
  if (flag.long_name() == "profile" && flag.choices().empty()) {
    return profiles();
  }
  return {flag.choices().begin(), flag.choices().end()};
}

}  // namespace

std::vector<std::string> completion_candidates(
    const arg::Command& root,
    std::span<const std::string> words,
    const std::function<std::vector<std::string>()>& profiles) {
  // The last word is the one being completed; every word before it is
  // complete, and the subcommands among them name the active scope.
  const usize complete_count = words.empty() ? 0 : words.size() - 1;
  const arg::Command* command = &root;
  for (usize at = 0; at < complete_count; ++at) {
    for (const arg::Command& sub : command->subcommands()) {
      if (sub.name() == words[at]) {
        command = &sub;
        break;
      }
    }
  }
  const std::string partial = words.empty() ? std::string() : words.back();
  const std::string previous =
      complete_count >= 1 ? words[complete_count - 1] : std::string();
  const std::vector<const arg::Arg*> flags = visible_flags(root, *command);

  // A value position completes its flag's values, whether the value is
  // the word being completed (`--color <TAB>`) or its tail after an
  // equals sign (`--color=a<TAB>`).
  std::string value_prefix;
  const arg::Arg* value_flag = nullptr;
  if (previous.starts_with("--")) {
    value_flag = flag_named(flags, previous.substr(2));
    if (value_flag != nullptr && value_flag->is_flag()) {
      value_flag = nullptr;
    }
  } else if (partial.starts_with("--")) {
    const usize equals = partial.find('=');
    if (equals != std::string::npos) {
      value_flag = flag_named(flags, partial.substr(2, equals - 2));
      if (value_flag != nullptr && !value_flag->is_flag()) {
        value_prefix = partial.substr(equals + 1);
      } else {
        value_flag = nullptr;
      }
    }
  }
  if (value_flag != nullptr) {
    std::vector<std::string> values =
        flag_value_candidates(*value_flag, profiles);
    std::vector<std::string> out;
    for (std::string& value : values) {
      if (value.starts_with(value_prefix)) {
        out.push_back(std::move(value));
      }
    }
    return out;
  }

  // A flag position completes the long flags the scope answers.
  if (partial.starts_with('-')) {
    std::vector<std::string> out;
    for (const arg::Arg* flag : flags) {
      const std::string long_flag = "--" + std::string(flag->long_name());
      if (long_flag.starts_with(partial)) {
        out.push_back(long_flag);
      }
    }
    return out;
  }

  // A verb position completes the subcommands; a leaf verb's position
  // is the shell's own file completion, which the script falls back to
  // when this returns nothing.
  if (command != &root) {
    return {};
  }
  std::vector<std::string> out;
  for (const arg::Command& sub : root.subcommands()) {
    if (std::string(sub.name()).starts_with(partial)) {
      out.emplace_back(sub.name());
    }
  }
  return out;
}

bool known_completion_shell(std::string_view shell) {
  return shell == "bash" || shell == "zsh" || shell == "fish" ||
         shell == "powershell";
}

std::string completion_script(std::string_view shell) {
  // The scripts are deliberately thin: they hand the partial command
  // line to `alcy __complete`, which walks the same command tree the
  // parser was built from, and fall back to the shell's own file
  // completion when it answers nothing. One engine, four registers.
  if (shell == "bash") {
    return R"script(# bash completion for alcy
_alcy() {
    local candidates
    candidates=$(alcy __complete "${COMP_WORDS[@]:1}" 2>/dev/null)
    if [[ -n "$candidates" ]]; then
        COMPREPLY=($(compgen -W "$candidates" -- "${COMP_WORDS[COMP_CWORD]}"))
    fi
}
complete -o default -F _alcy alcy
)script";
  }
  if (shell == "zsh") {
    return R"script(#compdef alcy
# zsh completion for alcy
_alcy() {
    local -a candidates
    candidates=(${(f)"$(alcy __complete $words[2,-1] 2>/dev/null)"})
    if (( ${#candidates} )); then
        _describe -t alcy 'alcy' candidates
    else
        _files
    fi
}
if (( $+functions[compdef] )); then
    compdef _alcy alcy
fi
)script";
  }
  if (shell == "fish") {
    return R"script(# fish completion for alcy
function __alcy_candidates
    alcy __complete (commandline -opc)[2..-1] 2>/dev/null
end
complete -c alcy -a '(__alcy_candidates)'
)script";
  }
  // powershell: a native completer over the same engine. The shell has
  // no automatic file fallback for a native completer, so an empty
  // answer completes nothing.
  return R"script(# powershell completion for alcy
Register-ArgumentCompleter -CommandName alcy -Native -ScriptBlock {
    param($wordToComplete, $commandAst, $cursorPosition)
    $words = @($commandAst.CommandElements |
        Select-Object -Skip 1 | ForEach-Object { $_.ToString() })
    if ($cursorPosition -gt $commandAst.Extent.EndOffset) {
        $words += ''
    }
    & alcy __complete @words 2>$null | ForEach-Object {
        [System.Management.Automation.CompletionResult]::new(
            $_, $_, 'ParameterValue', $_)
    }
}
)script";
}

}  // namespace cli
