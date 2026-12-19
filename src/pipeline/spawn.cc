// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pipeline/spawn.h"

#include <algorithm>
#include <cstdlib>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "config/build_config.h"
#include "diag/origin.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/io/io_util.h"
#include "path/path.h"

#if BUILD_FLAG(IS_OS_WIN)
#include <windows.h>
#else
#include <errno.h>
#include <spawn.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#if BUILD_FLAG(IS_OS_APPLE)
#include <crt_externs.h>
#else
extern char** environ;
#endif
#endif

namespace pipeline {

// The head and tail a capture keeps in one diagnostic: the rest is
// counted and marked truncated rather than stored.
constexpr usize CAPTURE_KEEP = static_cast<usize>(32) * 1024;

namespace {

#if !BUILD_FLAG(IS_OS_ASMJS)
// The read size both capture branches drain a pipe in.
constexpr usize PIPE_READ_SIZE = 65536;
#endif

#if BUILD_FLAG(IS_OS_WIN)

// Minimal Windows quoting: wrap arguments containing whitespace or
// quotes, escaping interior quotes and trailing backslashes.
void append_quoted(std::string& command, const std::string& arg) {
  bool quote =
      arg.empty() || arg.find_first_of(" \t\n\v\"") != std::string::npos;
  if (!quote) {
    command += arg;
    return;
  }
  command += '"';
  usize backslashes = 0;
  for (char c : arg) {
    if (c == '\\') {
      ++backslashes;
      continue;
    }
    if (c == '"') {
      command.append(backslashes * 2 + 1, '\\');
    } else {
      command.append(backslashes, '\\');
    }
    backslashes = 0;
    command += c;
  }
  command.append(backslashes * 2, '\\');
  command += '"';
}

std::string command_line(const std::vector<std::string>& argv) {
  std::string command;
  for (usize i = 0; i < argv.size(); ++i) {
    if (i > 0) {
      command += ' ';
    }
    append_quoted(command, argv[i]);
  }
  return command;
}

// Waits for the child and reads its exit status, closing the handle either
// way. A Windows process a signal ended is reported as an exit status with
// the exception bit set rather than as a signal.
base::Result<SpawnOutcome, SpawnError> finish_wait(HANDLE process) {
  if (::WaitForSingleObject(process, INFINITE) != WAIT_OBJECT_0) {
    ::CloseHandle(process);
    return base::make_err(SpawnError::WaitFailed);
  }
  DWORD code = 0;
  const BOOL ok = ::GetExitCodeProcess(process, &code);
  ::CloseHandle(process);
  if (ok == 0) {
    return base::make_err(SpawnError::WaitFailed);
  }
  return base::make_ok(SpawnOutcome{.code = static_cast<i32>(code),
                                    .signaled = code >= 0xC0000000u});
}
// Whether `file` is a regular file a process start here can run: on
// Windows the suffix names the kinds a process start runs.
bool is_executable(const path::Path& file) {
  if (!io::is_file(std::string(file.as_view()))) {
    return false;
  }
  const std::string_view spelling = file.as_view();
  const usize dot = spelling.rfind('.');
  if (dot == std::string_view::npos) {
    return false;
  }
  std::string suffix(spelling.substr(dot));
  std::transform(suffix.begin(), suffix.end(), suffix.begin(), ::tolower);
  return suffix == ".exe" || suffix == ".com";
}

#elif !BUILD_FLAG(IS_OS_ASMJS)

std::vector<char*> child_argv(std::span<const std::string> argv) {
  std::vector<char*> args;
  args.reserve(argv.size() + 1);
  for (const std::string& arg : argv) {
    // posix_spawnp takes a mutable argv and does not write through it.
    // ast-grep-ignore: no-const-cast
    args.push_back(const_cast<char*>(arg.c_str()));
  }
  args.push_back(nullptr);
  return args;
}

char** child_env() {
#if BUILD_FLAG(IS_OS_APPLE)
  return *_NSGetEnviron();
#else
  return ::environ;
#endif
}

// Waits for the child and reads its status as an exit or a signal. A status
// that reports neither cannot be read as a result of the child, so it is
// reported as the wait failing rather than as an exit code that was never
// there.
base::Result<SpawnOutcome, SpawnError> finish_wait(pid_t pid) {
  i32 status = 0;
  if (::waitpid(pid, &status, 0) < 0) {
    return base::make_err(SpawnError::WaitFailed);
  }
  if (WIFSIGNALED(status)) {
    return base::make_ok(SpawnOutcome{
        .code = static_cast<i32>(WTERMSIG(status)), .signaled = true});
  }
  if (!WIFEXITED(status)) {
    return base::make_err(SpawnError::WaitFailed);
  }
  return base::make_ok(
      SpawnOutcome{.code = static_cast<i32>(WEXITSTATUS(status))});
}

// Whether `file` is a regular file this process may execute.
bool is_executable(const path::Path& file) {
  struct stat info{};
  return ::stat(file.c_str(), &info) == 0 && S_ISREG(info.st_mode) &&
         ::access(file.c_str(), X_OK) == 0;
}

#endif

#if !BUILD_FLAG(IS_OS_ASMJS)

// Whether `name` already spells a path, so the search does not apply.
bool path_named(std::string_view name) {
  if (name.find('/') != std::string_view::npos) {
    return true;
  }
#if BUILD_FLAG(IS_OS_WIN)
  return name.find('\\') != std::string_view::npos;
#else
  return false;
#endif
}

// The spellings a bare name is probed under in each PATH entry.
std::vector<std::string> candidate_names(std::string_view name) {
  std::vector<std::string> names;
  names.emplace_back(name);
#if BUILD_FLAG(IS_OS_WIN)
  names.emplace_back(std::string(name) + ".exe");
  names.emplace_back(std::string(name) + ".com");
#endif
  return names;
}

#endif

}  // namespace

std::optional<path::Path> resolve_executable(std::string_view name) {
#if BUILD_FLAG(IS_OS_ASMJS)
  // WebAssembly has no process model, so nothing resolves.
  (void)name;
  return std::nullopt;
#else
  if (path_named(name)) {
    base::Result<path::Path, path::PathError> direct =
        path::Path::from_native(name);
    if (direct.is_ok()) {
      path::Path spelled = std::move(direct).unwrap();
      if (is_executable(spelled)) {
        return spelled;
      }
    }
    return std::nullopt;
  }
  const char* const path_env = ::getenv("PATH");
  if (path_env == nullptr) {
    return std::nullopt;
  }
  const std::vector<std::string> names = candidate_names(name);
  for (const std::string_view entry : path::path_list_entries(path_env)) {
    // An empty entry names the process's own directory; the search
    // skips it rather than run whatever happens to sit there.
    if (entry.empty()) {
      continue;
    }
    base::Result<path::Path, path::PathError> dir =
        path::Path::from_native(entry);
    if (dir.is_err()) {
      continue;
    }
    const path::Path spelled_dir = std::move(dir).unwrap();
    for (const std::string& candidate : names) {
      path::Path found = spelled_dir.join(candidate);
      if (is_executable(found)) {
        return found;
      }
    }
  }
  return std::nullopt;
#endif
}

base::Result<SpawnOutcome, SpawnError> run_command(
    const std::vector<std::string>& argv) {
  if (argv.empty()) {
    return base::make_err(SpawnError::EmptyArgv);
  }
#if BUILD_FLAG(IS_OS_ASMJS)
  // WebAssembly has no process model.
  (void)argv;
  return base::make_err(SpawnError::SpawnFailed);
#elif BUILD_FLAG(IS_OS_WIN)
  std::string command = command_line(argv);
  STARTUPINFOA startup = {};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION info = {};
  if (::CreateProcessA(nullptr, command.data(), nullptr, nullptr, FALSE, 0,
                       nullptr, nullptr, &startup, &info) == 0) {
    return base::make_err(SpawnError::SpawnFailed);
  }
  ::CloseHandle(info.hThread);
  return finish_wait(info.hProcess);
#else
  std::vector<char*> args = child_argv(argv);
  pid_t pid = -1;
  // posix_spawnp resolves file through PATH; the child inherits
  // this environment explicitly for portability.
  if (::posix_spawnp(&pid, args[0], nullptr, nullptr, args.data(),
                     child_env()) != 0) {
    return base::make_err(SpawnError::SpawnFailed);
  }
  return finish_wait(pid);
#endif
}

base::Result<CapturedSpawn, SpawnError> run_command_capture(
    const std::vector<std::string>& argv) {
  if (argv.empty()) {
    return base::make_err(SpawnError::EmptyArgv);
  }
#if BUILD_FLAG(IS_OS_ASMJS)
  // WebAssembly has no process model.
  (void)argv;
  return base::make_err(SpawnError::SpawnFailed);
#elif BUILD_FLAG(IS_OS_WIN)
  SECURITY_ATTRIBUTES attributes = {};
  attributes.nLength = sizeof(attributes);
  attributes.bInheritHandle = TRUE;
  HANDLE read_end = nullptr;
  HANDLE write_end = nullptr;
  if (::CreatePipe(&read_end, &write_end, &attributes, 0) == 0) {
    return base::make_err(SpawnError::SpawnFailed);
  }
  // The child must not inherit the read end, which is this process's.
  if (::SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0) == 0) {
    ::CloseHandle(read_end);
    ::CloseHandle(write_end);
    return base::make_err(SpawnError::SpawnFailed);
  }
  std::string command = command_line(argv);
  STARTUPINFOA startup = {};
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESTDHANDLES;
  startup.hStdInput = ::GetStdHandle(STD_INPUT_HANDLE);
  startup.hStdOutput = write_end;
  startup.hStdError = ::GetStdHandle(STD_ERROR_HANDLE);
  PROCESS_INFORMATION info = {};
  if (::CreateProcessA(nullptr, command.data(), nullptr, nullptr, TRUE, 0,
                       nullptr, nullptr, &startup, &info) == 0) {
    ::CloseHandle(read_end);
    ::CloseHandle(write_end);
    return base::make_err(SpawnError::SpawnFailed);
  }
  ::CloseHandle(info.hThread);
  ::CloseHandle(write_end);
  u64 total = 0;
  char buffer[PIPE_READ_SIZE];
  DWORD read = 0;
  std::string output;
  while (::ReadFile(read_end, buffer, sizeof buffer, &read, nullptr) != 0) {
    total += static_cast<u64>(read);
    output.append(buffer, static_cast<usize>(read));
  }
  ::CloseHandle(read_end);
  base::Result<SpawnOutcome, SpawnError> ending = finish_wait(info.hProcess);
  if (ending.is_err()) {
    return base::make_err(std::move(ending).unwrap_err());
  }
  return base::make_ok(CapturedSpawn{.outcome = std::move(ending).unwrap(),
                                     .output = std::move(output),
                                     .output_bytes = total});
#else
  i32 pipefd[2];
  if (::pipe(pipefd) != 0) {
    return base::make_err(SpawnError::SpawnFailed);
  }
  posix_spawn_file_actions_t actions;
  if (::posix_spawn_file_actions_init(&actions) != 0) {
    ::close(pipefd[0]);
    ::close(pipefd[1]);
    return base::make_err(SpawnError::SpawnFailed);
  }
  // The child's standard output is the write end, renamed onto file
  // descriptor 1; the read end is this process's and does not travel.
  ::posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDOUT_FILENO);
  ::posix_spawn_file_actions_addclose(&actions, pipefd[0]);
  std::vector<char*> args = child_argv(argv);
  pid_t pid = -1;
  char** env = child_env();
  const i32 spawn_result =
      ::posix_spawnp(&pid, args[0], &actions, nullptr, args.data(), env);
  ::posix_spawn_file_actions_destroy(&actions);
  ::close(pipefd[1]);
  if (spawn_result != 0) {
    ::close(pipefd[0]);
    return base::make_err(SpawnError::SpawnFailed);
  }
  u64 total = 0;
  std::string output;
  char buffer[PIPE_READ_SIZE];
  bool drained = true;
  for (;;) {
    const isize read = ::read(pipefd[0], buffer, sizeof buffer);
    if (read > 0) {
      total += static_cast<u64>(read);
      output.append(buffer, static_cast<usize>(read));
      continue;
    }
    if (read == 0 || errno != EINTR) {
      drained = read == 0;
      break;
    }
  }
  ::close(pipefd[0]);
  base::Result<SpawnOutcome, SpawnError> ending = finish_wait(pid);
  if (!drained) {
    // The child's bytes were lost before the end of the pipe, so the count
    // is one of what was actually written.
    if (ending.is_ok()) {
      return base::make_err(SpawnError::WaitFailed);
    }
    return base::make_err(std::move(ending).unwrap_err());
  }
  if (ending.is_err()) {
    return base::make_err(std::move(ending).unwrap_err());
  }
  return base::make_ok(CapturedSpawn{.outcome = std::move(ending).unwrap(),
                                     .output = std::move(output),
                                     .output_bytes = total});
#endif
}

void keep_head_tail(std::string_view bytes,
                    std::string& prefix,
                    std::string& suffix,
                    u64& total,
                    bool& truncated) {
  total = static_cast<u64>(bytes.size());
  truncated = bytes.size() > 2 * CAPTURE_KEEP;
  prefix = std::string(bytes.substr(0, std::min(bytes.size(), CAPTURE_KEEP)));
  if (truncated) {
    suffix = std::string(bytes.substr(bytes.size() - CAPTURE_KEEP));
  } else {
    suffix = std::string(bytes.substr(prefix.size()));
  }
}

SpawnReceipt spawn_receipt(std::string_view program,
                           const SpawnOutcome& outcome,
                           std::string_view stdout_all,
                           std::string_view stderr_all) {
  SpawnReceipt receipt;
  receipt.outcome = outcome;
  receipt.outcome_valid = true;
  receipt.program = std::string(program);
  keep_head_tail(stdout_all, receipt.stdout_prefix, receipt.stdout_suffix,
                 receipt.stdout_bytes, receipt.stdout_truncated);
  keep_head_tail(stderr_all, receipt.stderr_prefix, receipt.stderr_suffix,
                 receipt.stderr_bytes, receipt.stderr_truncated);
  return receipt;
}

diag::Origin process_origin_of(const SpawnReceipt& receipt) {
  diag::ProcessOrigin origin;
  origin.tool = "process";
  origin.program = receipt.program;
  origin.status = receipt.outcome.signaled ? diag::ProcessStatus::Signal
                                           : diag::ProcessStatus::Exit;
  origin.status_code = receipt.outcome.code;
  origin.has_status_code = receipt.outcome_valid && !receipt.outcome.signaled;
  origin.output_path = receipt.output_path;
  origin.standard_output = diag::CapturedOutput{
      .prefix = receipt.stdout_prefix,
      .suffix = receipt.stdout_suffix,
      .total_bytes = receipt.stdout_bytes,
      .truncated = receipt.stdout_truncated,
  };
  origin.standard_error = diag::CapturedOutput{
      .prefix = receipt.stderr_prefix,
      .suffix = receipt.stderr_suffix,
      .total_bytes = receipt.stderr_bytes,
      .truncated = receipt.stderr_truncated,
  };
  return diag::process_origin(origin);
}

}  // namespace pipeline
