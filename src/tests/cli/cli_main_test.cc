// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "cli/cli_main.h"

#include <iostream>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "cli/fmt_command.h"
#include "cli/result_code.h"
#include "codegen/target.h"
#include "config/build_config.h"
#include "doctest/doctest.h"
#include "fpag/base/numeric.h"
#include "fpag/debug/logger.h"
#include "fpag/io/file_handle.h"
#include "fpag/io/io_util.h"
#include "fpag/io/temp_dir.h"
#include "path/path.h"
#include "tests/util/test_util.h"

// The descriptor numbers come from io::, as they do everywhere else in
// the tree, so only the calls, the open flags and the null device are
// left to spell differently. Emscripten has the POSIX ones.
#if BUILD_FLAG(IS_OS_WIN)
#include <direct.h>
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>

#include <cstdio>

namespace {
constexpr const char* NULL_DEVICE = "NUL";
// A capture holds bytes the compiler wrote, so it is opened in binary:
// the CRT would otherwise turn each newline into a pair on the way out
// and a case comparing them would see the difference.
constexpr i32 BINARY_FLAG = _O_BINARY;

// Windows prefixes every open flag with an underscore. The permission
// mask is spelled with the symbolic names from <sys/stat.h> because the
// two systems do not agree on the number: 0644 is not
// _S_IREAD | _S_IWRITE.
constexpr i32 READ_FLAGS = _O_RDONLY | BINARY_FLAG;
constexpr i32 WRITE_FLAGS = _O_WRONLY | _O_CREAT | _O_TRUNC | BINARY_FLAG;
constexpr i32 TRUNCATE_FLAGS = _O_RDWR | _O_CREAT | _O_TRUNC | BINARY_FLAG;
constexpr i32 FILE_MODE = _S_IREAD | _S_IWRITE;

i32 open_file(const char* path, i32 flags) {
  return ::_open(path, flags, FILE_MODE);
}
i32 open_null_device() {
  return ::_open(NULL_DEVICE, _O_RDWR);
}
i32 close_descriptor(i32 fd) {
  return ::_close(fd);
}
i32 dup_descriptor(i32 fd) {
  return ::_dup(fd);
}
i32 replace_descriptor(i32 from, i32 to) {
  return ::_dup2(from, to);
}
bool change_working_directory(const std::string& path) {
  return ::_chdir(path.c_str()) == 0;
}

// Restores the working directory when the scope ends, so a test that
// enters one - directly, or through a run that changes directory -
// leaves the process where it found it.
class ScopedWorkingDirectory {
 public:
  ScopedWorkingDirectory() : saved_(io::current_working_directory()) {}
  explicit ScopedWorkingDirectory(const std::string& path)
      : saved_(io::current_working_directory()) {
    entered_ = change_working_directory(path);
  }
  ~ScopedWorkingDirectory() {
    if (entered_ && !saved_.empty()) {
      change_working_directory(saved_);
    }
  }
  ScopedWorkingDirectory(const ScopedWorkingDirectory&) = delete;
  ScopedWorkingDirectory& operator=(const ScopedWorkingDirectory&) = delete;

  [[nodiscard]] bool ok() const { return entered_; }

 private:
  std::string saved_;
  bool entered_ = true;
};
}  // namespace
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>

namespace {
constexpr const char* NULL_DEVICE = "/dev/null";
// The CRT here has no text mode to opt out of, so there is no binary
// flag to pass; the constant keeps the two branches spelled alike.
constexpr i32 BINARY_FLAG = 0;
constexpr i32 READ_FLAGS = O_RDONLY | BINARY_FLAG;
constexpr i32 WRITE_FLAGS = O_WRONLY | O_CREAT | O_TRUNC | BINARY_FLAG;
constexpr i32 TRUNCATE_FLAGS = O_RDWR | O_CREAT | O_TRUNC | BINARY_FLAG;
constexpr i32 FILE_MODE = 0644;

i32 open_file(const char* path, i32 flags) {
  return ::open(path, flags, FILE_MODE);
}
i32 open_null_device() {
  return ::open(NULL_DEVICE, O_RDWR);
}
i32 close_descriptor(i32 fd) {
  return ::close(fd);
}
i32 dup_descriptor(i32 fd) {
  return ::dup(fd);
}
i32 replace_descriptor(i32 from, i32 to) {
  return ::dup2(from, to);
}
bool change_working_directory(const std::string& path) {
  return ::chdir(path.c_str()) == 0;
}

// Restores the working directory when the scope ends, so a test that
// enters one - directly, or through a run that changes directory -
// leaves the process where it found it.
class ScopedWorkingDirectory {
 public:
  ScopedWorkingDirectory() : saved_(io::current_working_directory()) {}
  explicit ScopedWorkingDirectory(const std::string& path)
      : saved_(io::current_working_directory()) {
    entered_ = change_working_directory(path);
  }
  ~ScopedWorkingDirectory() {
    if (entered_ && !saved_.empty()) {
      change_working_directory(saved_);
    }
  }
  ScopedWorkingDirectory(const ScopedWorkingDirectory&) = delete;
  ScopedWorkingDirectory& operator=(const ScopedWorkingDirectory&) = delete;

  [[nodiscard]] bool ok() const { return entered_; }

 private:
  std::string saved_;
  bool entered_ = true;
};
}  // namespace
#endif

// Emscripten has no system linker and cannot spawn a process, so a case
// that needs either cannot run there. Nothing else about a case depends
// on the host: the file system, the terminal and the compiler are all
// present, which is why the exclusion is per case rather than per file.
#if BUILD_FLAG(IS_OS_ASMJS)
#define ALCY_TEST_LINKS 0
#else
#define ALCY_TEST_LINKS 1
#endif

namespace cli {

namespace {

bool write_all(io::TempDir& dir, std::string_view rel, std::string_view text) {
  std::string bytes(text);
  if (rel.ends_with("alcy.toml") &&
      bytes.find("[package]") != std::string::npos &&
      bytes.find("[modules]") == std::string::npos) {
    bytes = "[modules]\ninclude = [\"*\"]\n\n" + bytes;
  }
  return dir.write_file(rel, bytes);
}

// Writes the one-module package manifest a check of `rel` needs:
// a check reads a package, so the module is the file stem and the
// manifest names it the way [modules] spells it.
bool write_probe_manifest(io::TempDir& dir, std::string_view rel) {
  const std::string stem(rel.substr(0, rel.size() - 3));
  std::string manifest = "[package]\n";
  manifest += "name = \"probe\"\n";
  manifest += "version = \"0.1.0\"\n";
  manifest += "license = \"\"\n\n";
  manifest += "[modules]\n";
  manifest += "include = [\"";
  manifest += stem;
  manifest += "\"]\n\n";
  manifest += "[[bin]]\n";
  manifest += "name = \"probe\"\n";
  manifest += "path = \"";
  manifest += rel;
  manifest += "\"\n";
  return dir.write_file("alcy.toml", manifest);
}

i32 run_check_on(io::TempDir& dir, std::string_view rel) {
  const std::string stem(rel.substr(0, rel.size() - 3));
  std::string manifest = "[package]\n";
  manifest += "name = \"probe\"\n";
  manifest += "version = \"0.1.0\"\n";
  manifest += "license = \"\"\n\n";
  manifest += "[modules]\n";
  manifest += "include = [\"";
  manifest += stem;
  manifest += "\"]\n\n";
  manifest += "[[bin]]\n";
  manifest += "name = \"probe\"\n";
  manifest += "path = \"";
  manifest += rel;
  manifest += "\"\n";
  if (!dir.write_file("alcy.toml", manifest)) {
    return -1;
  }
  const std::string target(dir.path());
  std::vector<std::string> storage{"alcy", "check", target};
  std::vector<char*> argv;
  argv.reserve(storage.size());
  for (std::string& arg : storage) {
    argv.push_back(arg.data());
  }
  return cli_main(static_cast<i32>(argv.size()), argv.data());
}

// Standard output is the test process's own, so reading what the
// compiler reported means taking it for a while and giving it back.
class CapturedStdout {
 public:
  explicit CapturedStdout(const std::string& path) : path_(path) {
    // doctest reports through std::cout, whose buffer belongs to the
    // descriptor being replaced. Flushing keeps its pending lines out of
    // the capture, where they would read as the compiler's.
    std::cout.flush();
    file_ = static_cast<i32>(open_file(path.c_str(), TRUNCATE_FLAGS));
    if (file_ < 0) {
      return;
    }
    saved_ = static_cast<i32>(dup_descriptor(io::STDOUT_FD));
    if (saved_ < 0) {
      close_descriptor(file_);
      file_ = -1;
      return;
    }
    replace_descriptor(file_, io::STDOUT_FD);
  }

  ~CapturedStdout() { finish(); }

  CapturedStdout(const CapturedStdout&) = delete;
  CapturedStdout& operator=(const CapturedStdout&) = delete;

  // Idempotent, so the destructor can call it for the cases that never
  // got this far.
  void finish() {
    if (file_ < 0) {
      return;
    }
    // The same reason again, on the way back: whatever doctest queued
    // belongs to the terminal, not to the next capture.
    std::cout.flush();
    std::fflush(stdout);
    close_descriptor(io::STDOUT_FD);
    replace_descriptor(saved_, io::STDOUT_FD);
    close_descriptor(saved_);
    close_descriptor(file_);
    file_ = -1;
    text_ = io::read_file(path_);
    std::remove(path_.c_str());
  }

  bool ok() const { return file_ >= 0; }
  // Empty until the descriptor is back.
  std::string text() {
    finish();
    return text_;
  }

 private:
  std::string path_;
  i32 file_ = -1;
  i32 saved_ = -1;
  std::string text_;
};

// The same, for the stream `run` announces itself on.
class CapturedStderr {
 public:
  explicit CapturedStderr(const std::string& path) : path_(path) {
    file_ = static_cast<i32>(open_file(path.c_str(), TRUNCATE_FLAGS));
    if (file_ < 0) {
      return;
    }
    saved_ = static_cast<i32>(dup_descriptor(io::STDERR_FD));
    if (saved_ < 0) {
      close_descriptor(file_);
      file_ = -1;
      return;
    }
    replace_descriptor(file_, io::STDERR_FD);
  }

  ~CapturedStderr() { finish(); }

  CapturedStderr(const CapturedStderr&) = delete;
  CapturedStderr& operator=(const CapturedStderr&) = delete;

  void finish() {
    if (file_ < 0) {
      return;
    }
    std::fflush(stderr);
    close_descriptor(io::STDERR_FD);
    replace_descriptor(saved_, io::STDERR_FD);
    close_descriptor(saved_);
    close_descriptor(file_);
    file_ = -1;
    text_ = io::read_file(path_);
    std::remove(path_.c_str());
  }

  bool ok() const { return file_ >= 0; }

  std::string text() {
    finish();
    return text_;
  }

 private:
  std::string path_;
  i32 file_ = -1;
  i32 saved_ = -1;
  std::string text_;
};

// Discards whatever the compiler writes, for the cases that assert on
// the exit code and the file rather than on the output. Without it a
// passing run prints the diagnostics a case provoked - an `error[E4020]`
// from a case that wanted one - beside a green `SUCCESS!`.
class SilencedOutput {
 public:
  SilencedOutput() {
    // doctest reports through std::cout, whose buffer belongs to the
    // descriptor being replaced. Anything queued there would be discarded
    // too, and the run would print no results at all.
    std::cout.flush();
    null_ = static_cast<i32>(open_null_device());
    if (null_ < 0) {
      return;
    }
    saved_out_ = static_cast<i32>(dup_descriptor(io::STDOUT_FD));
    saved_err_ = static_cast<i32>(dup_descriptor(io::STDERR_FD));
    if (saved_out_ < 0 || saved_err_ < 0) {
      return;
    }
    replace_descriptor(null_, io::STDOUT_FD);
    replace_descriptor(null_, io::STDERR_FD);
  }

  ~SilencedOutput() {
    if (null_ >= 0) {
      close_descriptor(null_);
    }
    if (saved_out_ < 0 || saved_err_ < 0) {
      return;
    }
    close_descriptor(io::STDOUT_FD);
    close_descriptor(io::STDERR_FD);
    replace_descriptor(saved_out_, io::STDOUT_FD);
    replace_descriptor(saved_err_, io::STDERR_FD);
    close_descriptor(saved_out_);
    close_descriptor(saved_err_);
    // As in the constructor, on the way back.
    std::cout.flush();
  }

  SilencedOutput(const SilencedOutput&) = delete;
  SilencedOutput& operator=(const SilencedOutput&) = delete;

 private:
  i32 null_ = -1;
  i32 saved_out_ = -1;
  i32 saved_err_ = -1;
};

// Puts the program on standard input, which is the test process's own,
// and gives the project its own back afterwards.
i32 run_compile_stdin(io::TempDir& dir,
                      std::string_view program,
                      std::string_view output,
                      std::string_view emit = "executable") {
  const std::string source = dir.join("piped.al");
  const std::string text(program);
  if (text.empty()) {
    // io::write_file declines an empty span, and the empty program is
    // exactly one case here, so the file is created directly.
    const i32 empty = static_cast<i32>(open_file(source.c_str(), WRITE_FLAGS));
    if (empty < 0 || close_descriptor(empty) != 0) {
      return -1;
    }
  } else {
    const std::span<const u8> bytes(reinterpret_cast<const u8*>(text.data()),
                                    text.size());
    if (!io::write_file(bytes, source)) {
      return -1;
    }
  }

  // Restored below, so one case's program is not the next case's.
  const i32 saved = static_cast<i32>(dup_descriptor(io::STDIN_FD));
  if (saved < 0) {
    return -1;
  }
  const i32 piped = static_cast<i32>(open_file(source.c_str(), READ_FLAGS));
  if (piped < 0 || replace_descriptor(piped, io::STDIN_FD) < 0) {
    if (piped >= 0) {
      close_descriptor(piped);
    }
    close_descriptor(saved);
    return -1;
  }
  close_descriptor(piped);

  const std::string out = dir.join(output);
  const std::string mode(emit);
  std::vector<std::string> storage{"alcy",   "compile", "--stdin",   "-o",  out,
                                   "--emit", mode,      "--backend", "llvm"};
  std::vector<char*> argv;
  argv.reserve(storage.size());
  for (std::string& arg : storage) {
    argv.push_back(arg.data());
  }
  const i32 code = cli_main(static_cast<i32>(argv.size()), argv.data());

  close_descriptor(io::STDIN_FD);
  replace_descriptor(saved, io::STDIN_FD);
  close_descriptor(saved);
  return code;
}

}  // namespace

#if ALCY_TEST_LINKS
TEST_CASE("Compile reads a program from standard input") {
#if !ALCY_BACKEND_LLVM
  // The direct backend writes a module, not the object, IR, or
  // executable this case builds; its own project covers what it writes.
  return;
#endif
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_compile_stdin_ok_");
  // SilencedOutput silenced;
  CHECK(run_compile_stdin(dir,
                          "fn main() -> i32 {\n"
                          "  print(\"hi\")\n"
                          "  ret 0\n"
                          "}\n",
                          "piped.ll") == 0);
  CHECK(io::is_file(dir.join("piped.ll")));
}
#endif

#if ALCY_TEST_LINKS
TEST_CASE("Compile reports a program piped in under the name <stdin>") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_compile_stdin_bad_");
  // A type error, so the diagnostic names the source it came from.
  SilencedOutput silenced;
  CHECK(run_compile_stdin(dir,
                          "fn main() -> i32 {\n"
                          "  x: u8 := 42i32\n"
                          "  ret 0\n"
                          "}\n",
                          "piped.ll") != 0);
}
#endif

TEST_CASE("Compile reads an empty pipe as an empty program") {
#if !ALCY_BACKEND_LLVM
  // The direct backend writes a module, not the object, IR, or
  // executable this case builds; its own project covers what it writes.
  return;
#endif
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_compile_stdin_empty_");
  // Zero bytes, then whatever an empty file would be.
  SilencedOutput silenced;
  CHECK(run_compile_stdin(dir, "", "piped.ll", "llvm-ir") == 0);
}

TEST_CASE("Compile refuses a target alongside standard input") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_compile_stdin_both_");
  const bool setup = write_all(dir, "main.al", "fn main() {\n}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  const std::string target = dir.join("main.al");
  const std::string out = dir.join("piped.ll");
  std::vector<std::string> storage{"alcy", "compile", "--stdin",
                                   "-o",   out,       target};
  std::vector<char*> argv;
  argv.reserve(storage.size());
  for (std::string& arg : storage) {
    argv.push_back(arg.data());
  }
  SilencedOutput silenced;
  CHECK(cli_main(static_cast<i32>(argv.size()), argv.data()) != 0);
}

TEST_CASE("Compile refuses standard input without a named output") {
  io::TempDir dir =
      io::TempDir::create_unique("alcy_cli_compile_stdin_no_out_");
  std::vector<std::string> storage{"alcy", "compile", "--stdin"};
  std::vector<char*> argv;
  argv.reserve(storage.size());
  for (std::string& arg : storage) {
    argv.push_back(arg.data());
  }
  SilencedOutput silenced;
  CHECK(cli_main(static_cast<i32>(argv.size()), argv.data()) != 0);
}

TEST_CASE("Check accepts a well-typed file") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_check_ok_test_");
  const bool setup = write_all(dir, "ok.al",
                               "struct Point { x: i32, y: i32 }\n"
                               "fn main() {\n"
                               "  p := Point { x: 1, y: 2 }\n"
                               "  _ := p.x + p.y\n"
                               "}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  SilencedOutput silenced;
  CHECK(run_check_on(dir, "ok.al") == 0);
}

TEST_CASE("Check rejects a mistyped file") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_check_bad_test_");
  const bool setup = write_all(dir, "bad.al",
                               "fn main() {\n"
                               "  x: u8 := 42i32\n"
                               "}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  SilencedOutput silenced;
  CHECK(run_check_on(dir, "bad.al") != 0);
}

TEST_CASE("Check rejects a non-exhaustive match") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_check_match_test_");
  const bool setup = write_all(dir, "bad.al",
                               "enum Choice { Yes, No(i32) }\n"
                               "fn f(c: Choice) -> i32 {\n"
                               "  ret match c {\n"
                               "    Yes => 1,\n"
                               "  }\n"
                               "}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  SilencedOutput silenced;
  CHECK(run_check_on(dir, "bad.al") != 0);
}

i32 run_compile_on(io::TempDir& dir,
                   std::string_view rel,
                   std::string_view output,
                   std::string_view emit = "executable") {
  const std::string target = dir.join(rel);
  const std::string out = dir.join(output);
  std::vector<std::string> storage{
      "alcy",   "compile",         target,      "-o",  out,
      "--emit", std::string(emit), "--backend", "llvm"};
  std::vector<char*> argv;
  argv.reserve(storage.size());
  for (std::string& arg : storage) {
    argv.push_back(arg.data());
  }
  return cli_main(static_cast<i32>(argv.size()), argv.data());
}

// An object needs a target machine, and the wasm build has none linked
// in, which is why `emit_mode_test` compiles its object half out there.
#if !BUILD_FLAG(IS_OS_ASMJS)
TEST_CASE("Compile emits an object file") {
#if !ALCY_BACKEND_LLVM
  // The direct backend writes a module, not the object, IR, or
  // executable this case builds; its own project covers what it writes.
  return;
#endif
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_compile_object_");
  const bool setup = write_all(dir, "main.al",
                               "fn main() {\n"
                               "  print(\"hi\")\n"
                               "}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  SilencedOutput silenced;
  CHECK(run_compile_on(dir, "main.al", "main.o", "object") == 0);
  CHECK(io::is_file(dir.join("main.o")));
  const std::optional<std::string> bytes = io::read_file(dir.join("main.o"));
  CHECK(bytes.has_value());
  if (bytes.has_value()) {
    CHECK(tests::is_object_bytes(*bytes));
  }
}

#endif

TEST_CASE("Compile emits textual IR") {
#if !ALCY_BACKEND_LLVM
  // The direct backend writes a module, not the object, IR, or
  // executable this case builds; its own project covers what it writes.
  return;
#endif
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_compile_ir_test_");
  const bool setup = write_all(dir, "main.al",
                               "fn main() -> i32 {\n"
                               "  print(\"hi\")\n"
                               "  ret 0\n"
                               "}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  SilencedOutput silenced;
  CHECK(run_compile_on(dir, "main.al", "main.ll", "llvm-ir") == 0);
  const std::optional<std::string> ir = io::read_file(dir.join("main.ll"));
  CHECK(ir.has_value());
  if (ir.has_value()) {
    CHECK(ir->find("define") != std::string::npos);
  }
}

TEST_CASE("Compile emits Alcy IR text") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_compile_alcy_ir_");
  const bool setup = write_all(dir, "main.al",
                               "fn main() -> i32 {\n"
                               "  ret 0\n"
                               "}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  const std::string target = dir.join("main.al");
  const std::string out = dir.join("main.ir");
  std::vector<std::string> storage{"alcy", "compile", target, "-o",
                                   out,    "--emit",  "ir"};
  std::vector<char*> argv;
  argv.reserve(storage.size());
  for (std::string& arg : storage) {
    argv.push_back(arg.data());
  }
  SilencedOutput silenced;
  CHECK(cli_main(static_cast<i32>(argv.size()), argv.data()) == 0);
  const std::optional<std::string> text = io::read_file(out);
  CHECK(text.has_value());
  if (text.has_value()) {
    CHECK(text->starts_with("// Alcy IR, format 1, pointer width "));
    CHECK(text->find("fn main(") != std::string::npos);
  }
}

TEST_CASE("Compile emits Alcy IR without a backend") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_compile_ir_none_");
  const bool setup = write_all(dir, "main.al",
                               "fn main() -> i32 {\n"
                               "  ret 0\n"
                               "}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  const std::string target = dir.join("main.al");
  const std::string out = dir.join("main.ir");
  std::vector<std::string> storage{"alcy",      "compile", target, "-o",
                                   out,         "--emit",  "ir",   "--json",
                                   "--backend", "direct"};
  std::vector<char*> argv;
  argv.reserve(storage.size());
  for (std::string& arg : storage) {
    argv.push_back(arg.data());
  }
  CapturedStdout captured(dir.join("captured.txt"));
  CHECK(captured.ok());
  if (!captured.ok()) {
    return;
  }
  CHECK(cli_main(static_cast<i32>(argv.size()), argv.data()) == 0);
  const std::string document = captured.text();
  CHECK(document.find("\"backend\":\"none\"") != std::string::npos);
  CHECK(document.find("\"diagnostics\":[]") != std::string::npos);
  CHECK(io::is_file(out));
}

TEST_CASE("Compile rejects an unknown emit mode") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_compile_emit_");
  const bool setup = write_all(dir, "main.al",
                               "fn main() {\n"
                               "}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  SilencedOutput silenced;
  CHECK(run_compile_on(dir, "main.al", "main.o", "bitcode") != 0);
}

#if ALCY_TEST_LINKS
TEST_CASE("Compile links an executable") {
#if !ALCY_BACKEND_LLVM
  // The direct backend writes a module, not the object, IR, or
  // executable this case builds; its own project covers what it writes.
  return;
#endif
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_compile_exe_");
  const bool setup = write_all(dir, "main.al",
                               "fn main() -> i32 {\n"
                               "  ret 3\n"
                               "}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  SilencedOutput silenced;
  CHECK(run_compile_on(dir, "main.al", "main_exe") == 0);
}
#endif

TEST_CASE("Compile creates nonexistent directory") {
#if !ALCY_BACKEND_LLVM
  // The direct backend writes a module, not the object, IR, or
  // executable this case builds; its own project covers what it writes.
  return;
#endif
  io::TempDir dir =
      io::TempDir::create_unique("alcy_cli_compile_bad_output_test_");
  const bool setup = write_all(dir, "main.al",
                               "fn main() {\n"
                               "}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  SilencedOutput silenced;
  CHECK(run_compile_on(dir, "main.al", "no-such-dir/main.o", "object") == 0);
  CHECK(io::is_file(dir.join("no-such-dir/main.o")));
}

TEST_CASE("Build rejects a single file") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_build_file_test_");
  const bool setup = write_all(dir, "main.al",
                               "fn main() {\n"
                               "}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  const std::string target = dir.join("main.al");
  std::vector<std::string> storage{"alcy", "build", target, "--backend",
                                   "llvm"};
  std::vector<char*> argv;
  argv.reserve(storage.size());
  for (std::string& arg : storage) {
    argv.push_back(arg.data());
  }
  SilencedOutput silenced;
  CHECK(cli_main(static_cast<i32>(argv.size()), argv.data()) != 0);
}

bool write_package(io::TempDir& dir,
                   std::string_view rel,
                   std::string_view program) {
  return write_all(dir, std::string(rel) + "/alcy.toml",
                   "[package]\nname = \"app\"\nversion = \"0.1.0\"\nlicense = "
                   "\"\"\n\n[modules]\ninclude = [\"*\"]\n\n"
                   "[[bin]]\nname = \"app\"\npath = \"main.al\"\n") &&
         write_all(dir, std::string(rel) + "/main.al", program);
}

bool write_toolchain(io::TempDir& dir,
                     std::string_view rel,
                     std::string_view text) {
  return write_all(dir, std::string(rel) + "/.alcy/toolchain.toml", text);
}

bool write_profile(io::TempDir& dir,
                   std::string_view rel,
                   std::string_view text) {
  return write_all(dir, std::string(rel) + "/.alcy/profile.toml", text);
}

i32 run_verb_with(std::string_view verb,
                  io::TempDir& dir,
                  std::string_view rel,
                  std::span<const std::string_view> extra) {
  const std::string target = dir.join(rel);
  std::vector<std::string> storage{"alcy", std::string(verb)};
  for (const std::string_view arg : extra) {
    storage.emplace_back(arg);
  }
  storage.push_back(target);
  std::vector<char*> argv;
  argv.reserve(storage.size());
  for (std::string& arg : storage) {
    argv.push_back(arg.data());
  }
  return cli_main(static_cast<i32>(argv.size()), argv.data());
}

i32 run_build_with(io::TempDir& dir,
                   std::string_view rel,
                   std::span<const std::string_view> extra) {
  return run_verb_with("build", dir, rel, extra);
}
i32 run_build_on(io::TempDir& dir, std::string_view rel) {
  return run_build_with(dir, rel, {});
}

i32 run_lint_with(io::TempDir& dir,
                  std::string_view rel,
                  std::span<const std::string_view> extra) {
  return run_verb_with("lint", dir, rel, extra);
}

i32 run_lint_on(io::TempDir& dir, std::string_view rel) {
  return run_lint_with(dir, rel, {});
}

constexpr std::string_view LINT_FIX_PROGRAM =
    "fn main() -> i32 {\n"
    "  mut n := 0\n"
    "  while true {\n"
    "    n = n + 1\n"
    "    if n > 3 {\n"
    "      break\n"
    "    }\n"
    "  }\n"
    "  ret n\n"
    "}\n";

TEST_CASE("Lint --fix rewrites the repair a rule is sure of") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_lint_fix_");
  const bool setup = write_package(dir, "proj", LINT_FIX_PROGRAM);
  CHECK(setup);
  if (!setup) {
    return;
  }
  {
    SilencedOutput silenced;
    const std::vector<std::string_view> args{"--fix"};
    CHECK(run_lint_with(dir, "proj", std::span<const std::string_view>(args)) ==
          0);
  }
  const std::string fixed = io::read_file(dir.join("proj/main.al"));
  CHECK(fixed.find("while true") == std::string::npos);
  CHECK(fixed.find("loop") != std::string::npos);
}

TEST_CASE("Lint --fix clears a denied finding it repairs") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_lint_fix_deny_");
  const bool setup = write_package(dir, "proj", LINT_FIX_PROGRAM) &&
                     write_all(dir, "proj/.alcy/lint.toml",
                               "[rules]\nwhile-true = \"deny\"\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  {
    SilencedOutput silenced;
    const std::vector<std::string_view> args{"--fix"};
    CHECK(run_lint_with(dir, "proj", std::span<const std::string_view>(args)) ==
          0);
  }
  const std::string fixed = io::read_file(dir.join("proj/main.al"));
  CHECK(fixed.find("while true") == std::string::npos);
}

TEST_CASE("Lint without --fix leaves the source alone") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_lint_no_fix_");
  const bool setup = write_package(dir, "proj", LINT_FIX_PROGRAM);
  CHECK(setup);
  if (!setup) {
    return;
  }
  {
    SilencedOutput silenced;
    CHECK(run_lint_on(dir, "proj") == 0);
  }
  const std::string unchanged = io::read_file(dir.join("proj/main.al"));
  CHECK(unchanged.find("while true") != std::string::npos);
  CHECK(unchanged.find("loop") == std::string::npos);
}

// Two packages under one temp dir, named for the roots the cases give.
bool write_two_packages(io::TempDir& dir) {
  return write_package(dir, "a", "fn main() -> i32 {\n  ret 0\n}\n") &&
         write_package(dir, "b", "fn main() -> i32 {\n  ret 0\n}\n");
}

i32 run_verb_on_roots(std::string_view verb,
                      io::TempDir& dir,
                      const std::vector<std::string>& extra) {
  std::vector<std::string> storage{"alcy", std::string(verb), dir.join("a"),
                                   dir.join("b")};
  storage.insert(storage.end(), extra.begin(), extra.end());
  std::vector<char*> argv;
  argv.reserve(storage.size());
  for (std::string& arg : storage) {
    argv.push_back(arg.data());
  }
  return cli_main(static_cast<i32>(argv.size()), argv.data());
}

TEST_CASE("Lint lints every root it is named") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_multiroot_lint_");
  const bool setup = write_two_packages(dir);
  CHECK(setup);
  if (!setup) {
    return;
  }
  {
    SilencedOutput silenced;
    CHECK(run_verb_on_roots("lint", dir, {"--color=never"}) == 0);
  }
  const std::string untouched = io::read_file(dir.join("a/main.al"));
  CHECK(untouched.find("ret 0") != std::string::npos);
}

TEST_CASE("Check refuses a module scope that names no module") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_mod_unknown_");
  const bool setup =
      write_all(dir, "main.al", "fn main() -> i32 {\n  ret 0\n}\n") &&
      write_probe_manifest(dir, "main.al");
  CHECK(setup);
  if (!setup) {
    return;
  }
  const std::string dir_arg(dir.path());
  std::vector<std::string> storage{"alcy",  "check", dir_arg,
                                   "--mod", "maain", "--color=never"};
  std::vector<char*> argv;
  argv.reserve(storage.size());
  for (std::string& arg : storage) {
    argv.push_back(arg.data());
  }
  CapturedStderr errors(dir.join("stderr.txt"));
  CHECK(errors.ok());
  if (!errors.ok()) {
    return;
  }
  CHECK(cli_main(static_cast<i32>(argv.size()), argv.data()) != 0);
  const std::string reported = errors.text();
  CHECK(reported.find("names no module of this package: maain") !=
        std::string::npos);
  CHECK(reported.find("did you mean main?") != std::string::npos);
}

TEST_CASE("Check takes several roots and counts them together") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_multiroot_check_");
  const bool setup =
      write_package(dir, "a", "fn main() -> i32 {\n  ret 0\n}\n") &&
      write_package(dir, "b", "fn main() -> i32 {\n  ret \"x\"\n}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  CapturedStdout captured(dir.join("stdout.txt"));
  CHECK(captured.ok());
  if (!captured.ok()) {
    return;
  }
  CapturedStderr errors(dir.join("stderr.txt"));
  CHECK(errors.ok());
  if (!errors.ok()) {
    return;
  }
  CHECK(run_verb_on_roots("check", dir, {"--color=never"}) != 0);
  // Each root announces itself before its configurations run; the two
  // packages share a manifest name, so the announce repeats.
  const std::string announced = errors.text();
  usize announce_count = 0;
  for (usize at = announced.find("Checking  package app");
       at != std::string::npos;
       at = announced.find("Checking  package app", at + 1)) {
    ++announce_count;
  }
  CHECK(announce_count == 2);
  CHECK(announced.find("ret \"x\"") != std::string::npos);
  // The receipt counts every root's configuration: one failed of two.
  const std::string result = captured.text();
  CHECK(result.find("1 of 2 checks") != std::string::npos);
}

#if ALCY_TEST_LINKS
TEST_CASE("Build finds the manifest above the working directory") {
#if !ALCY_BACKEND_LLVM
  // The direct backend writes a module, not the executable this case
  // builds.
  return;
#endif
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_build_walkup_");
  const bool setup = write_package(dir, "proj",
                                   "fn main() -> i32 {\n"
                                   "  ret 0\n"
                                   "}\n") &&
                     dir.make_dir("proj/src");
  CHECK(setup);
  if (!setup) {
    return;
  }
  // The run happens from a package directory that holds no manifest of
  // its own: the nearest manifest above is the one that governs, and
  // the run behaves as the same command from the package root would.
  ScopedWorkingDirectory scoped(dir.join("proj/src"));
  CHECK(scoped.ok());
  if (!scoped.ok()) {
    return;
  }
  char arg0[] = "alcy";
  char arg1[] = "build";
  char* argv[] = {arg0, arg1, nullptr};
  const i32 code = cli_main(2, argv);
  CHECK(code == 0);
}

TEST_CASE("Build -C acts from the directory it names") {
#if !ALCY_BACKEND_LLVM
  // The direct backend writes a module, not the executable this case
  // builds.
  return;
#endif
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_build_directory_");
  const bool setup = write_package(dir, "proj",
                                   "fn main() -> i32 {\n"
                                   "  ret 0\n"
                                   "}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  // A relative output resolves against the named directory, not against
  // the caller's own: the run acts as if it had changed directory
  // first. The guard puts the process back, since the run itself
  // changes directory and nothing restores it.
  ScopedWorkingDirectory scoped;
  CHECK(scoped.ok());
  const std::string into = dir.join("proj");
  const std::string_view extra[] = {"-C", into, "-o", "out/app"};
  SilencedOutput silenced;
  CHECK(run_build_with(dir, "proj", extra) == 0);
  CHECK(io::file_size(dir.join("proj/out/app")) > 0);
}

TEST_CASE("Build builds every root it is named") {
#if !ALCY_BACKEND_LLVM
  // The direct backend writes a module, not the executable this case
  // builds.
  return;
#endif
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_multiroot_build_");
  const bool setup = write_two_packages(dir);
  CHECK(setup);
  if (!setup) {
    return;
  }
  CapturedStdout captured(dir.join("stdout.txt"));
  CHECK(captured.ok());
  if (!captured.ok()) {
    return;
  }
  CapturedStderr errors(dir.join("stderr.txt"));
  CHECK(errors.ok());
  if (!errors.ok()) {
    return;
  }
  CHECK(run_verb_on_roots("build", dir, {"--color=never"}) == 0);
  // Each root writes beside its own manifest, and the receipt counts
  // the pair as the targets they built.
  const codegen::Target host = codegen::host_target();
  const std::string exe = host.is_windows() ? "app.exe" : "app";
  const std::string suffix = host.triple + "/" + exe;
  CHECK(io::file_size(dir.join("a/out/" + suffix)) > 0);
  CHECK(io::file_size(dir.join("b/out/" + suffix)) > 0);
  const std::string result = captured.text();
  CHECK(result.find("Built     2 targets") != std::string::npos);
}

TEST_CASE("Build reads the config directory --config-dir names first") {
#if !ALCY_BACKEND_LLVM
  // The direct backend writes a module, not the executable this case
  // links.
  return;
#endif
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_build_configdir_");
  const bool setup = write_package(dir, "proj",
                                   "fn main() -> i32 {\n"
                                   "  ret 0\n"
                                   "}\n") &&
                     write_toolchain(dir, "proj", "linker = \"\"\n") &&
                     write_all(dir, "shared/toolchain.toml",
                               "linker = \"alcy-no-such-driver-xyz\"\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  // The package's own file answers without the flag; the named
  // directory answers before it with the flag, so the run fails on the
  // driver the shared file names.
  SilencedOutput silenced;
  CHECK(run_build_on(dir, "proj") == 0);
  const std::string shared = dir.join("shared");
  const std::string_view extra[] = {"--config-dir", shared};
  CHECK(run_build_with(dir, "proj", extra) != 0);
}

TEST_CASE("Build reads the manifest --manifest names from the same root") {
#if !ALCY_BACKEND_LLVM
  // The direct backend writes a module, not the executable this case
  // builds.
  return;
#endif
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_build_manifest_");
  const bool setup =
      write_package(dir, "proj",
                    "fn main() -> i32 {\n"
                    "  ret 0\n"
                    "}\n") &&
      write_all(dir, "variant.toml",
                "[package]\nname = \"renamed\"\nversion = \"0.1.0\"\nlicense "
                "= \"\"\n\n[modules]\ninclude = [\"*\"]\n\n[[bin]]\nname = "
                "\"renamed\"\npath = \"main.al\"\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  // The substituted manifest names the package and the entry source the
  // way the root's own manifest would: module paths resolve against the
  // root, which stays where the run found it, so the build writes the
  // renamed program under the root's out/ and not beside the variant.
  const std::string variant = dir.join("variant.toml");
  const std::string_view extra[] = {"--manifest", variant};
  SilencedOutput silenced;
  CHECK(run_build_with(dir, "proj", extra) == 0);
  // The executable carries the platform's suffix, which the linker
  // appends and which the build does not strip.
  const std::string triple = codegen::host_triple();
  std::string renamed = dir.join("proj/out/" + triple + "/renamed");
  renamed += path::executable_suffix();
  std::string app = dir.join("proj/out/" + triple + "/app");
  app += path::executable_suffix();
  CHECK(io::file_size(renamed) > 0);
  CHECK(!io::is_file(app));
}

TEST_CASE("Build reads the linker from toolchain.toml") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_build_linker_");
  const bool setup =
      write_package(dir, "proj",
                    "fn main() -> i32 {\n"
                    "  ret 0\n"
                    "}\n") &&
      write_toolchain(dir, "proj", "linker = \"alcy-no-such-driver-xyz\"\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  // A link failure proves the file was read rather than ignored.
  SilencedOutput silenced;
  CHECK(run_build_on(dir, "proj") != 0);
}

TEST_CASE("Build treats an empty linker as the default") {
#if !ALCY_BACKEND_LLVM
  // The direct backend writes a module, not the object, IR, or
  // executable this case builds; its own project covers what it writes.
  return;
#endif
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_build_linker_empty_");
  const bool setup = write_package(dir, "proj",
                                   "fn main() -> i32 {\n"
                                   "  ret 0\n"
                                   "}\n") &&
                     write_toolchain(dir, "proj", "linker = \"\"\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  SilencedOutput silenced;
  CHECK(run_build_on(dir, "proj") == 0);
}

TEST_CASE("Build links the arguments toolchain.toml names") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_build_link_args_");
  const bool setup =
      write_package(dir, "proj",
                    "fn main() -> i32 {\n"
                    "  ret 0\n"
                    "}\n") &&
      write_toolchain(dir, "proj",
                      "link-args = [\"/alcy-no-such-link-flag-xyz\"]\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  // The driver is handed the file's own list, and names an input it
  // cannot open. A slash keeps every linker from reading it as an
  // unknown option it may only warn about.
  SilencedOutput silenced;
  CHECK(run_build_on(dir, "proj") != 0);
}

#if BUILD_FLAG(IS_OS_POSIX) && ALCY_BACKEND_LLVM
TEST_CASE("A windows cross-link failure names the windows linker") {
  // The failure this case asserts is the cross one: a POSIX host whose
  // clang is a compiler driver with no flag shaping into a PE/COFF
  // linker. A Windows host links the same command natively and
  // succeeds, so there is no failure to name there.
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_link_pe_hint_");
  const bool setup =
      write_all(dir, "proj/alcy.toml",
                "[package]\nname = \"app\"\nversion = \"0.1.0\"\nlicense = "
                "\"\"\ntargets = [\"x86_64-pc-windows-msvc\"]\n\n"
                "[modules]\ninclude = [\"*\"]\n\n"
                "[[bin]]\nname = \"app\"\npath = \"main.al\"\n") &&
      write_all(dir, "proj/main.al", "fn main() -> i32 {\n  ret 0\n}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  // The host's clang is a compiler driver, and no flag shaping turns it
  // into a PE/COFF linker; the hint belongs to the failure, where the
  // driver's own output already lies.
  CapturedStderr captured(dir.join("stderr.txt"));
  CHECK(captured.ok());
  if (!captured.ok()) {
    return;
  }
  const std::string_view extra[] = {"--target=x86_64-pc-windows-msvc",
                                    "--linker=clang", "--color=never"};
  CHECK(run_build_with(dir, "proj", extra) != 0);
  CHECK(captured.text().find("lld-link") != std::string::npos);
}
#endif

namespace {

// Builds `rel` with `extra` arguments and answers the exit code with
// what the build reported on standard output.
struct BuiltWithOutput {
  i32 code = 1;
  std::string out;
};

BuiltWithOutput run_build_captured(io::TempDir& dir,
                                   std::string_view rel,
                                   std::span<const std::string_view> extra) {
  BuiltWithOutput built;
  const std::string target = dir.join(rel);
  std::vector<std::string> storage{"alcy", "build"};
  for (const std::string_view arg : extra) {
    storage.emplace_back(arg);
  }
  storage.push_back(target);
  std::vector<char*> argv;
  argv.reserve(storage.size());
  for (std::string& arg : storage) {
    argv.push_back(arg.data());
  }
  CapturedStdout captured(dir.join("captured.txt"));
  if (!captured.ok()) {
    return built;
  }
  built.code = cli_main(static_cast<i32>(argv.size()), argv.data());
  built.out = captured.text();
  return built;
}

}  // namespace

TEST_CASE("Build reports a cache hit on a second build") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_build_cache_");
  const bool setup = write_package(dir, "proj",
                                   "fn main() -> i32 {\n"
                                   "  ret 0\n"
                                   "}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  // `--emit=ir-bc` writes the binary without linking, so the case runs
  // where no link driver exists.
  const std::string_view emit[] = {"--emit", "ir-bc"};
  const BuiltWithOutput first = run_build_captured(dir, "proj", emit);
  CHECK(first.code == 0);
  CHECK(first.out.find("cache miss") != std::string::npos);
  const std::string artifact =
      "proj/out/" + std::string(codegen::host_triple()) + "/app.irb";
  const std::string first_bytes = io::read_file(dir.join(artifact));
  CHECK(!first_bytes.empty());
  const BuiltWithOutput second = run_build_captured(dir, "proj", emit);
  CHECK(second.code == 0);
  CHECK(second.out.find("cache hit") != std::string::npos);
  // A hit answers the same bytes the miss wrote.
  CHECK(io::read_file(dir.join(artifact)) == first_bytes);
}

TEST_CASE("Build with --no-cache consults nothing") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_build_cold_");
  const bool setup = write_package(dir, "proj",
                                   "fn main() -> i32 {\n"
                                   "  ret 0\n"
                                   "}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  const std::string_view emit[] = {"--emit", "ir-bc"};
  const BuiltWithOutput first = run_build_captured(dir, "proj", emit);
  CHECK(first.code == 0);
  const std::string_view off[] = {"--emit", "ir-bc", "--no-cache"};
  const BuiltWithOutput second = run_build_captured(dir, "proj", off);
  CHECK(second.code == 0);
  // Off stays quiet the way an unmeasured peak does: no outcome to name.
  CHECK(second.out.find("cache") == std::string::npos);
}

TEST_CASE("A profile backend falls back with a warning") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_backend_fallback_");
  const bool setup =
      write_package(dir, "proj",
                    "fn main() -> i32 {\n"
                    "  ret 0\n"
                    "}\n") &&
      write_profile(dir, "proj", "[debug]\nbackend = \"direct\"\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
#if ALCY_BACKEND_LLVM
  const std::string_view extra[] = {"--emit=llvm-ir", "--json"};
  const BuiltWithOutput built = run_build_captured(dir, "proj", extra);
  CHECK(built.code == 0);
  CHECK(built.out.find("\"severity\":\"warning\"") != std::string::npos);
  CHECK(built.out.find("falling back to") != std::string::npos);
  CHECK(built.out.find("direct") != std::string::npos);
  CHECK(built.out.find("llvm-ir") != std::string::npos);
#else
  (void)run_build_captured;
#endif
}

TEST_CASE("A CLI backend request fails instead of falling back") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_backend_cli_strict_");
  const bool setup = write_all(dir, "main.al",
                               "fn main() -> i32 {\n"
                               "  ret 0\n"
                               "}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  const std::string target = dir.join("main.al");
  std::vector<std::string> storage{"alcy",    "compile",          target,
                                   "-o",      dir.join("out.ll"), "--emit",
                                   "llvm-ir", "--backend",        "direct"};
  std::vector<char*> argv;
  argv.reserve(storage.size());
  for (std::string& arg : storage) {
    argv.push_back(arg.data());
  }
  SilencedOutput silenced;
  CHECK(cli_main(static_cast<i32>(argv.size()), argv.data()) != 0);
}

TEST_CASE("Build reports a broken profile file") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_build_profile_bad_");
  const bool setup = write_package(dir, "proj",
                                   "fn main() -> i32 {\n"
                                   "  ret 0\n"
                                   "}\n") &&
                     write_profile(dir, "proj", "[fast\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  // The file is parsed before anything is emitted, so the failure proves
  // it was read rather than ignored.
  SilencedOutput silenced;
  CHECK(run_build_on(dir, "proj") != 0);
}

#if BUILD_FLAG(IS_OS_POSIX)
TEST_CASE("Build reports an unreadable profile file") {
  if (::geteuid() == 0) {
    // Root reads past file permissions, so the case cannot be posed.
    return;
  }
  io::TempDir dir =
      io::TempDir::create_unique("alcy_cli_build_profile_denied_");
  const bool setup =
      write_package(dir, "proj",
                    "fn main() -> i32 {\n"
                    "  ret 0\n"
                    "}\n") &&
      write_profile(dir, "proj", "[debug]\non-panic = \"backtrace\"\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  const std::string profile = dir.join("proj/.alcy/profile.toml");
  SilencedOutput silenced;
  // Readable, the setting parses and the build stands; unreadable, the
  // profile is refused rather than silently replaced by the default.
  CHECK(run_build_on(dir, "proj") == 0);
  CHECK(::chmod(profile.c_str(), 0) == 0);
  CHECK(run_build_on(dir, "proj") != 0);
}
#endif

TEST_CASE("Build refuses a profile nothing declares") {
  io::TempDir dir =
      io::TempDir::create_unique("alcy_cli_build_profile_unknown_");
  const bool setup = write_package(dir, "proj",
                                   "fn main() -> i32 {\n"
                                   "  ret 0\n"
                                   "}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  const std::string_view extra[] = {"--profile", "nope"};
  SilencedOutput silenced;
  CHECK(run_build_with(dir, "proj", extra) != 0);
}

TEST_CASE("Build accepts a profile the package declares") {
#if !ALCY_TEST_LINKS
  return;
#endif
#if !ALCY_BACKEND_LLVM
  // An optimizing profile needs a backend that optimizes.
  return;
#endif
  io::TempDir dir =
      io::TempDir::create_unique("alcy_cli_build_profile_declared_");
  const bool setup = write_package(dir, "proj",
                                   "fn main() -> i32 {\n"
                                   "  ret 0\n"
                                   "}\n") &&
                     write_profile(dir, "proj", "[fast]\nopt-level = \"o2\"\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  const std::string_view extra[] = {"--profile", "fast"};
  SilencedOutput silenced;
  CHECK(run_build_with(dir, "proj", extra) == 0);
}

TEST_CASE("A link argument flag replaces the file's list rather than join it") {
#if !ALCY_BACKEND_LLVM
  // The direct backend writes a module, not the object, IR, or
  // executable this case builds; its own project covers what it writes.
  return;
#endif
  io::TempDir dir =
      io::TempDir::create_unique("alcy_cli_build_link_args_flag_");
  const bool setup =
      write_package(dir, "proj",
                    "fn main() -> i32 {\n"
                    "  ret 0\n"
                    "}\n") &&
      write_toolchain(dir, "proj",
                      "link-args = [\"/alcy-no-such-link-flag-xyz\"]\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  const std::string target = dir.join("proj");
  // One the driver takes without complaint, so reaching it at all is the
  // success: the file's own argument would still have failed the link.
  std::vector<std::string> storage{"alcy", "build", target, "--link-args=-v"};
  std::vector<char*> argv;
  argv.reserve(storage.size());
  for (std::string& arg : storage) {
    argv.push_back(arg.data());
  }
  SilencedOutput silenced;
  CHECK(cli_main(static_cast<i32>(argv.size()), argv.data()) == 0);
}

TEST_CASE("compile links the arguments it was given") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_compile_link_args_");
  const bool setup =
      write_all(dir, "main.al", "fn main() -> i32 {\n  ret 0\n}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  const std::string target = dir.join("main.al");
  std::vector<std::string> storage{"alcy", "compile", target,
                                   "--link-args=/alcy-no-such-link-flag-xyz"};
  std::vector<char*> argv;
  argv.reserve(storage.size());
  for (std::string& arg : storage) {
    argv.push_back(arg.data());
  }
  SilencedOutput silenced;
  CHECK(cli_main(static_cast<i32>(argv.size()), argv.data()) != 0);
}

TEST_CASE("run links the arguments it was given") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_run_link_args_");
  const bool setup = write_package(dir, "proj",
                                   "fn main() -> i32 {\n"
                                   "  ret 0\n"
                                   "}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  const std::string target = dir.join("proj");
  std::vector<std::string> storage{"alcy", "run", target,
                                   "--link-args=/alcy-no-such-link-flag-xyz"};
  std::vector<char*> argv;
  argv.reserve(storage.size());
  for (std::string& arg : storage) {
    argv.push_back(arg.data());
  }
  SilencedOutput silenced;
  CHECK(cli_main(static_cast<i32>(argv.size()), argv.data()) != 0);
}
#endif

TEST_CASE("Time trace writes its phases beside the json result") {
#if !ALCY_BACKEND_LLVM
  // The direct backend writes a module, not the object, IR, or
  // executable this case builds; its own project covers what it writes.
  return;
#endif
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_trace_test_");
  const bool setup = write_all(dir, "main.al",
                               "fn main() -> i32 {\n"
                               "  print(\"hi\")\n"
                               "  ret 0\n"
                               "}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  const std::string target = dir.join("main.al");
  const std::string out = dir.join("main.ll");
  const std::string trace_path = dir.join("trace.json");
  std::vector<std::string> storage{
      "alcy",      "compile", target,         "-o",
      out,         "--emit",  "llvm-ir",      "--json",
      "--backend", "llvm",    "--time-trace", trace_path};
  std::vector<char*> argv;
  argv.reserve(storage.size());
  for (std::string& arg : storage) {
    argv.push_back(arg.data());
  }
  CapturedStdout captured(dir.join("captured.txt"));
  CHECK(captured.ok());
  if (!captured.ok()) {
    return;
  }
  CHECK(cli_main(static_cast<i32>(argv.size()), argv.data()) == 0);
  const std::string document = captured.text();
  CHECK(document.find("\"traceEvents\"") == std::string::npos);
  // The result envelope stays one JSON object on standard output; the
  // trace belongs to the file --time-trace named.
  CHECK(document.find("\"wall_ns\"") != std::string::npos);
  CHECK(!document.empty());
  CHECK(document.back() == '\n');
  CHECK(document.find('\n') == document.size() - 1);
  const std::string trace = io::read_file(trace_path);
  CHECK(trace.find("\"traceEvents\"") != std::string::npos);
  // A viewer names its tracks from metadata events; without them it
  // shows the raw process and thread numbers instead.
  CHECK(trace.find("\"process_name\"") != std::string::npos);
  CHECK(trace.find("\"thread_name\"") != std::string::npos);
  CHECK(trace.find("\"main\"") != std::string::npos);
  CHECK(trace.find("\"analyze\"") != std::string::npos);
  CHECK(trace.find("\"lower\"") != std::string::npos);
  CHECK(trace.find("\"borrow\"") != std::string::npos);
  // The resident set sampled on a cadence, as counter events a viewer
  // draws over the phases.
#if !BUILD_FLAG(IS_OS_ASMJS)
  CHECK(trace.find("\"vm_rss\"") != std::string::npos);
#endif
}

TEST_CASE("Timings render the phases as a tree") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_trace_text_test_");
  const bool setup =
      write_all(dir, "main.al", "fn main() -> i32 {\n  ret 0\n}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  CHECK(write_probe_manifest(dir, "main.al"));
  const std::string dir_arg(dir.path());
  std::vector<std::string> storage{"alcy", "-t", "check", dir_arg};
  std::vector<char*> argv;
  argv.reserve(storage.size());
  for (std::string& arg : storage) {
    argv.push_back(arg.data());
  }
  CapturedStdout captured(dir.join("captured.txt"));
  CHECK(captured.ok());
  if (!captured.ok()) {
    return;
  }
  CHECK(cli_main(static_cast<i32>(argv.size()), argv.data()) == 0);
  const std::string text = captured.text();
  CHECK(text.find("timings") != std::string::npos);
  // The tree prunes phases below a share of their parent, so which ones
  // survive depends on the run's timings; that any phase renders as a
  // tree is the property this case is about.
  const bool has_phase = text.find("parse") != std::string::npos ||
                         text.find("analyze") != std::string::npos ||
                         text.find("lower") != std::string::npos ||
                         text.find("borrow") != std::string::npos;
  CHECK(has_phase);
  CHECK(text.find("\"traceEvents\"") == std::string::npos);
}

TEST_CASE("Time trace alone writes the file and keeps stdout to the result") {
  io::TempDir dir =
      io::TempDir::create_unique("alcy_cli_time_trace_only_test_");
  const bool setup =
      write_all(dir, "main.al", "fn main() -> i32 {\n  ret 0\n}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  const std::string target = dir.join("main.al");
  const std::string trace_path = dir.join("trace.json");
  CHECK(write_probe_manifest(dir, "main.al"));
  const std::string dir_arg(dir.path());
  std::vector<std::string> storage{"alcy", "check", dir_arg, "--time-trace",
                                   trace_path};
  std::vector<char*> argv;
  argv.reserve(storage.size());
  for (std::string& arg : storage) {
    argv.push_back(arg.data());
  }
  CapturedStdout captured(dir.join("captured.txt"));
  CHECK(captured.ok());
  if (!captured.ok()) {
    return;
  }
  CHECK(cli_main(static_cast<i32>(argv.size()), argv.data()) == 0);
  const std::string text = captured.text();
  CHECK(text.find("timings (") == std::string::npos);
  CHECK(text.find("\"traceEvents\"") == std::string::npos);
  const std::string trace = io::read_file(trace_path);
  CHECK(trace.find("\"traceEvents\"") != std::string::npos);
}

TEST_CASE("Time trace reports a file it cannot write") {
  io::TempDir dir =
      io::TempDir::create_unique("alcy_cli_time_trace_failure_test_");
  const bool setup =
      write_all(dir, "main.al", "fn main() -> i32 {\n  ret 0\n}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  const std::string target = dir.join("main.al");
  const std::string trace_path = dir.join("missing") + '/' + "trace.json";
  CHECK(write_probe_manifest(dir, "main.al"));
  const std::string dir_arg(dir.path());
  std::vector<std::string> storage{"alcy",         "check",    dir_arg,
                                   "--time-trace", trace_path, "--json"};
  std::vector<char*> argv;
  argv.reserve(storage.size());
  for (std::string& arg : storage) {
    argv.push_back(arg.data());
  }
  CapturedStdout captured(dir.join("captured.txt"));
  CHECK(captured.ok());
  if (!captured.ok()) {
    return;
  }
  CHECK(cli_main(static_cast<i32>(argv.size()), argv.data()) ==
        static_cast<i32>(ResultCode::TraceFailed));
  const std::string document = captured.text();
  CHECK(document.find("\"status\":\"error\"") != std::string::npos);
  CHECK(document.find("Cannot write time trace") != std::string::npos);
}

TEST_CASE("Json result carries diagnostics as data") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_json_diag_test_");
  const bool setup =
      write_all(dir, "bad.al", "fn main() -> i32 {\n  ret \"x\"\n}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  CHECK(write_probe_manifest(dir, "bad.al"));
  const std::string dir_arg(dir.path());
  std::vector<std::string> storage{"alcy", "check", dir_arg, "--json"};
  std::vector<char*> argv;
  argv.reserve(storage.size());
  for (std::string& arg : storage) {
    argv.push_back(arg.data());
  }
  CapturedStdout captured(dir.join("captured.txt"));
  CHECK(captured.ok());
  if (!captured.ok()) {
    return;
  }
  CHECK(cli_main(static_cast<i32>(argv.size()), argv.data()) != 0);
  const std::string document = captured.text();
  // An editor places the squiggle from the span, not by re-finding it.
  CHECK(document.find("\"status\":\"error\"") != std::string::npos);
  CHECK(document.find("\"severity\":\"error\"") != std::string::npos);
  CHECK(document.find("\"code\":") != std::string::npos);
  CHECK(document.find("\"file\":\"") != std::string::npos);
  CHECK(document.find("bad.al") != std::string::npos);
  CHECK(document.find("\"byte_offset\":") != std::string::npos);
  CHECK(document.find("\"byte_length\":") != std::string::npos);
  CHECK(document.find("error[E") == std::string::npos);
}

TEST_CASE("Text result reports the statistics it measured") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_stats_test_");
  const bool setup =
      write_all(dir, "main.al", "fn main() -> i32 {\n  ret 0\n}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  // --color=never because the sentence below is matched as plain text,
  // and whether a terminal is present is the host's to decide: under
  // Emscripten it is, and the verb arrives wrapped in escape codes.
  CHECK(write_probe_manifest(dir, "main.al"));
  const std::string dir_arg(dir.path());
  std::vector<std::string> storage{"alcy", "check", dir_arg, "--color=never"};
  std::vector<char*> argv;
  argv.reserve(storage.size());
  for (std::string& arg : storage) {
    argv.push_back(arg.data());
  }
  CapturedStdout captured(dir.join("captured.txt"));
  CHECK(captured.ok());
  if (!captured.ok()) {
    return;
  }
  CHECK(cli_main(static_cast<i32>(argv.size()), argv.data()) == 0);
  const std::string text = captured.text();
  CHECK(text.find("Checked   1 check  [1 file, 1 module, 1 function]") !=
        std::string::npos);
}

i32 run_run_on(io::TempDir& dir,
               std::string_view rel,
               const std::vector<std::string>& extra = {}) {
  const std::string target = dir.join(rel);
  std::vector<std::string> storage{"alcy", "run", target};
  storage.insert(storage.end(), extra.begin(), extra.end());
  std::vector<char*> argv;
  argv.reserve(storage.size());
  for (std::string& arg : storage) {
    argv.push_back(arg.data());
  }
  return cli_main(static_cast<i32>(argv.size()), argv.data());
}

i32 run_init_on(io::TempDir& dir, std::string_view rel) {
  const std::string target = dir.join(rel);
  std::vector<std::string> storage{"alcy", "init", target};
  std::vector<char*> argv;
  argv.reserve(storage.size());
  for (std::string& arg : storage) {
    argv.push_back(arg.data());
  }
  return cli_main(static_cast<i32>(argv.size()), argv.data());
}

#if ALCY_TEST_LINKS
TEST_CASE("Run executes a package and forwards its exit code") {
#if !ALCY_BACKEND_LLVM
  // The direct backend writes a module, not the object, IR, or
  // executable this case builds; its own project covers what it writes.
  return;
#endif
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_run_exit_test_");
  const bool setup = write_package(dir, "proj",
                                   "fn main() -> i32 {\n"
                                   "  ret 3\n"
                                   "}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  SilencedOutput silenced;
  CHECK(run_run_on(dir, "proj") == 3);
}

TEST_CASE("Run links the objects a dependency answered for") {
#if !ALCY_BACKEND_LLVM
  // The direct backend writes a module, not the object this case links.
  return;
#endif
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_run_dep_test_");
  const bool dep =
      write_all(dir, "dep/alcy.toml",
                "[package]\nname = \"dep\"\nversion = \"0.1.0\"\n"
                "license = \"\"\n\n[modules]\ninclude = [\"lib\"]\n\n"
                "[dependencies]\n\"alcy/std/core\" = {}\n\n"
                "[lib]\npath = \"lib.al\"\n") &&
      write_all(dir, "dep/lib.al", "pub fn answer() -> i32 {\n  ret 7\n}\n");
  const bool app =
      write_all(dir, "proj/alcy.toml",
                "[package]\nname = \"app\"\nversion = \"0.1.0\"\n"
                "license = \"\"\n\n[modules]\ninclude = [\"main\"]\n\n"
                "[dependencies]\n\"alcy/std/core\" = {}\n"
                "dep = { path = \"../dep\" }\n\n"
                "[[bin]]\nname = \"app\"\npath = \"main.al\"\n") &&
      write_all(dir, "proj/main.al",
                "use dep::answer\n\nfn main() -> i32 {\n  ret answer()\n}\n");
  CHECK(dep);
  CHECK(app);
  if (!dep || !app) {
    return;
  }
  // The library carries its object beside the summary only after its
  // own build, which a run does not perform.
  CHECK(run_build_on(dir, "dep") == 0);
  SilencedOutput silenced;
  CHECK(run_run_on(dir, "proj") == 7);
}

#endif

// The two cases below read the streams rather than discarding them.
#if ALCY_TEST_LINKS
TEST_CASE("Run announces the target before the program, not after") {
#if !ALCY_BACKEND_LLVM
  // The direct backend writes a module, not the object, IR, or
  // executable this case builds; its own project covers what it writes.
  return;
#endif
  // The label says whose output follows, so it has to come first: below
  // that output it would read as more of it.
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_run_announce_");
  // Written out because this program prints and write_package's manifest
  // names no std dependency.
  const bool setup =
      write_all(
          dir, "proj/alcy.toml",
          "[package]\nname = \"app\"\nversion = \"0.1.0\"\nlicense = \"\"\n\n"
          "[dependencies]\n\"alcy/std/*\" = {}\n\n"
          "[[bin]]\nname = \"app\"\npath = \"main.al\"\n") &&
      write_all(dir, "proj/main.al",
                "fn main() -> i32 {\n"
                "  println(\"marker\")\n"
                "  ret 0\n"
                "}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  // --color=never because the label is matched as plain text, and
  // whether standard error is a terminal is the host's to decide.
  CapturedStderr captured(dir.join("stderr.txt"));
  CapturedStdout out(dir.join("stdout.txt"));
  CHECK(captured.ok());
  if (!captured.ok()) {
    return;
  }
  CHECK(run_run_on(dir, "proj", {"--color=never"}) == 0);
  const std::string announced = captured.text();
  const std::string program = out.text();
  // Matched rather than compared whole, because the link driver adds a
  // warning of its own to this stream on some platforms.
  CHECK(announced.find("Building  package app (1 target)\n") !=
        std::string::npos);
  CHECK(announced.find("Running   app\n") != std::string::npos);
  CHECK(program.find("Running   app\n") == std::string::npos);
  CHECK(program.find("marker") != std::string::npos);
}

TEST_CASE("Run does not announce a program that failed to build") {
  // The announcement claims a process is about to start, so one made
  // before the compile would be a claim about work not yet done.
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_run_noannounce_");
  const bool setup = write_package(dir, "proj",
                                   "fn main() {\n"
                                   "  x: u8 := 42i32\n"
                                   "}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  // Both the announcement and the failure are standard error, so one
  // capture holds the whole story: what a run said, and what it did not.
  CapturedStderr reported(dir.join("stderr.txt"));
  CHECK(reported.ok());
  if (!reported.ok()) {
    return;
  }
  CHECK(run_run_on(dir, "proj", {"--color=never"}) != 0);
  const std::string said = reported.text();
  // Pinned for the same reason as above: a plain label would have been
  // plain, so its absence means something.
  CHECK(said.find("Running   app\n") == std::string::npos);
  // The failure was reported, so the absence above is the absence of an
  // announcement rather than of any output.
  CHECK(said.find("Type mismatch") != std::string::npos);
}

TEST_CASE("Run tolerates program arguments") {
#if !ALCY_BACKEND_LLVM
  // The direct backend writes a module, not the object, IR, or
  // executable this case builds; its own project covers what it writes.
  return;
#endif
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_run_args_test_");
  const bool setup = write_package(dir, "proj",
                                   "fn main() -> i32 {\n"
                                   "  ret 0\n"
                                   "}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  SilencedOutput silenced;
  CHECK(run_run_on(dir, "proj", {"hello", "world"}) == 0);
}

TEST_CASE("Run fails on a mistyped package") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_run_bad_test_");
  const bool setup = write_package(dir, "proj",
                                   "fn main() {\n"
                                   "  x: u8 := 42i32\n"
                                   "}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  SilencedOutput silenced;
  CHECK(run_run_on(dir, "proj") != 0);
}

TEST_CASE("Run rejects a single file") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_run_file_test_");
  const bool setup = write_all(dir, "main.al",
                               "fn main() -> i32 {\n"
                               "  ret 0\n"
                               "}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  // The split is the feature: a file belongs to `compile`, so `run`
  // fails rather than guessing.
  SilencedOutput silenced;
  CHECK(run_run_on(dir, "main.al") != 0);
}
#endif

TEST_CASE("Init creates a package in an existing directory") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_init_test_");
  SilencedOutput silenced;
  CHECK(run_init_on(dir, "proj") == 0);
  io::FileHandle manifest;
  CHECK(manifest.open(dir.join("proj/alcy.toml"), io::FileAccess::Read));
  io::FileHandle main;
  CHECK(main.open(dir.join("proj/main.al"), io::FileAccess::Read));
  CHECK(run_init_on(dir, "proj") != 0);
}

// Startup hands the debug logger a sink, without which an internal-error
// path traps instead of reporting. The assertion is about the state a run
// leaves rather than the state it found: every case in this binary shares
// one process, and a sink outlives the invocation that created it, so no
// case here can say the sink was absent beforehand.
TEST_CASE("Startup gives the debug logger a sink") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_init_test_");
  SilencedOutput silenced;
  CHECK(run_check_on(dir, "missing.al") != 0);
  CHECK(debug::debug_logger.has_sink());
}

namespace {

// The formatting command's argv, for the cases that name files rather
// than a directory to walk.
i32 run_fmt_args(std::span<const std::string_view> arguments) {
  std::vector<std::string> storage{"alcy", "fmt"};
  for (const std::string_view argument : arguments) {
    storage.emplace_back(argument);
  }
  std::vector<char*> argv;
  argv.reserve(storage.size());
  for (std::string& argument : storage) {
    argv.push_back(argument.data());
  }
  return cli_main(static_cast<i32>(argv.size()), argv.data());
}

// The same, over the package in the scratch directory that the command
// is handed as its one positional.
i32 run_fmt_with(io::TempDir& dir,
                 std::string_view rel,
                 std::span<const std::string_view> extra) {
  return run_verb_with("fmt", dir, rel, extra);
}

// The same, reading the program from standard input instead: the
// piped file stands in for stdin and the project's own stdin returns
// afterwards, as run_compile_stdin does for `compile`.
i32 run_fmt_stdin(io::TempDir& dir,
                  std::string_view program,
                  std::span<const std::string_view> extra) {
  const std::string source = dir.join("piped.al");
  const std::string text(program);
  if (text.empty()) {
    const i32 empty = static_cast<i32>(open_file(source.c_str(), WRITE_FLAGS));
    if (empty < 0 || close_descriptor(empty) != 0) {
      return -1;
    }
  } else {
    const std::span<const u8> bytes(reinterpret_cast<const u8*>(text.data()),
                                    text.size());
    if (!io::write_file(bytes, source)) {
      return -1;
    }
  }
  const i32 saved = static_cast<i32>(dup_descriptor(io::STDIN_FD));
  if (saved < 0) {
    return -1;
  }
  const i32 piped = static_cast<i32>(open_file(source.c_str(), READ_FLAGS));
  if (piped < 0 || replace_descriptor(piped, io::STDIN_FD) < 0) {
    if (piped >= 0) {
      close_descriptor(piped);
    }
    close_descriptor(saved);
    return -1;
  }
  close_descriptor(piped);

  std::vector<std::string> storage{"alcy", "fmt", "--stdin"};
  for (const std::string_view argument : extra) {
    storage.emplace_back(argument);
  }
  std::vector<char*> argv;
  argv.reserve(storage.size());
  for (std::string& argument : storage) {
    argv.push_back(argument.data());
  }
  const i32 code = cli_main(static_cast<i32>(argv.size()), argv.data());

  close_descriptor(io::STDIN_FD);
  replace_descriptor(saved, io::STDIN_FD);
  close_descriptor(saved);
  return code;
}

// A package whose manifest lists the given modules, so a command that
// reads the manifest has a list rather than a default.
bool write_listing_package(io::TempDir& dir,
                           std::string_view rel,
                           std::string_view modules,
                           std::string_view program) {
  return write_all(dir, std::string(rel) + "/alcy.toml",
                   std::string("[package]\nname = \"app\"\nversion = "
                               "\"0.1.0\"\nlicense = \"\"\n\n[modules]\n"
                               "include = [") +
                       std::string(modules) +
                       "]\n\n[[bin]]\nname = \"app\"\npath = "
                       "\"main.al\"\n") &&
         write_all(dir, std::string(rel) + "/main.al", program);
}

// A source whose only fault is its layout, and the layout fmt writes.
constexpr std::string_view UNALIGNED_PROGRAM =
    "fn main() -> i32 {\n"
    "      ret 0\n"
    "}\n";
constexpr std::string_view ALIGNED_PROGRAM =
    "fn main() -> i32 {\n"
    "  ret 0\n"
    "}\n";

}  // namespace

TEST_CASE("fmt --stdout carries the formatted text and nothing else") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_fmt_stdout_");
  const bool setup = write_all(dir, "one.al", UNALIGNED_PROGRAM);
  CHECK(setup);
  if (!setup) {
    return;
  }
  CapturedStdout captured(dir.join("captured.txt"));
  CHECK(captured.ok());
  if (!captured.ok()) {
    return;
  }
  const std::string file = dir.join("one.al");
  const std::vector<std::string_view> args{"--stdout", file};
  CHECK(run_fmt_args(std::span<const std::string_view>(args)) == 0);
  CHECK(captured.text() == ALIGNED_PROGRAM);
  // --stdout answers a stream, so the file keeps its layout.
  CHECK(io::read_file(dir.join("one.al")) == UNALIGNED_PROGRAM);
}

#if BUILD_FLAG(IS_OS_POSIX)
TEST_CASE("fmt reports a file it cannot read instead of its layout") {
  // The premise is the file's permission bits, which the CRT cannot pose
  // on Windows: _chmod reaches only the read-only attribute, and a
  // read-only file still reads.
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_fmt_denied_");
  const bool setup = write_all(dir, "denied.al", UNALIGNED_PROGRAM);
  CHECK(setup);
  if (!setup) {
    return;
  }
  const std::string path = dir.join("denied.al");
  CHECK(::chmod(path.c_str(), 0) == 0);
  {
    SilencedOutput silenced;
    const std::vector<std::string_view> args{"--check", path};
    CHECK(run_fmt_args(std::span<const std::string_view>(args)) ==
          static_cast<i32>(ResultCode::FmtFailed));
  }
  // The refusal is a reading one, not a layout one: the bytes are
  // intact, and nothing called the file unclean.
  CHECK(::chmod(path.c_str(), 0644) == 0);
  CHECK(io::read_file(path) == UNALIGNED_PROGRAM);
}
#endif

TEST_CASE("fmt --stdout refuses a target that names more than one file") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_fmt_stdout_many_");
  const bool setup = write_all(dir, "one.al", UNALIGNED_PROGRAM) &&
                     write_all(dir, "two.al", UNALIGNED_PROGRAM);
  CHECK(setup);
  if (!setup) {
    return;
  }
  {
    SilencedOutput silenced;
    const std::string one = dir.join("one.al");
    const std::string two = dir.join("two.al");
    const std::vector<std::string_view> args{"--stdout", one, two};
    CHECK(run_fmt_args(std::span<const std::string_view>(args)) ==
          static_cast<i32>(ResultCode::ArgParseError));
  }
  // Neither file is rewritten in place on the way to the refusal.
  CHECK(io::read_file(dir.join("one.al")) == UNALIGNED_PROGRAM);
  CHECK(io::read_file(dir.join("two.al")) == UNALIGNED_PROGRAM);
}

TEST_CASE("fmt formats a package whose other module does not parse") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_fmt_broken_");
  const bool setup =
      write_listing_package(dir, "proj", "\"main\", \"util\"",
                            UNALIGNED_PROGRAM) &&
      write_all(dir, "proj/util.al", "pub fn broken() -> i32 {\n  ret (\n}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  {
    SilencedOutput silenced;
    const std::span<const std::string_view> none;
    CHECK(run_fmt_with(dir, "proj", none) == 0);
  }
  CHECK(io::read_file(dir.join("proj/main.al")) == ALIGNED_PROGRAM);
}

TEST_CASE("fmt formats a source the manifest does not list") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_fmt_unlisted_");
  const bool setup =
      write_listing_package(dir, "proj", "\"main\"", ALIGNED_PROGRAM) &&
      write_all(dir, "proj/util.al", UNALIGNED_PROGRAM);
  CHECK(setup);
  if (!setup) {
    return;
  }
  {
    SilencedOutput silenced;
    const std::span<const std::string_view> none;
    CHECK(run_fmt_with(dir, "proj", none) == 0);
  }
  CHECK(io::read_file(dir.join("proj/util.al")) == ALIGNED_PROGRAM);
}

TEST_CASE("fmt --check reports a source the manifest does not list") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_fmt_check_unlisted_");
  const bool setup =
      write_listing_package(dir, "proj", "\"main\"", ALIGNED_PROGRAM) &&
      write_all(dir, "proj/util.al", UNALIGNED_PROGRAM);
  CHECK(setup);
  if (!setup) {
    return;
  }
  {
    SilencedOutput silenced;
    const std::vector<std::string_view> args{"--check"};
    CHECK(run_fmt_with(dir, "proj", std::span<const std::string_view>(args)) ==
          static_cast<i32>(ResultCode::FmtNotClean));
  }
  // A check names the file and leaves its layout alone.
  CHECK(io::read_file(dir.join("proj/util.al")) == UNALIGNED_PROGRAM);
}

TEST_CASE("fmt --stdin writes the formatted text and nothing else") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_fmt_stdin_");
  CapturedStdout captured(dir.join("captured.txt"));
  CHECK(captured.ok());
  if (!captured.ok()) {
    return;
  }
  const std::span<const std::string_view> none;
  CHECK(run_fmt_stdin(dir, UNALIGNED_PROGRAM, none) == 0);
  CHECK(captured.text() == ALIGNED_PROGRAM);
}

TEST_CASE("fmt --stdin --check answers clean and dirty by exit code") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_fmt_stdin_check_");
  {
    CapturedStdout captured(dir.join("clean.txt"));
    CHECK(captured.ok());
    if (!captured.ok()) {
      return;
    }
    // --color=never because the sentence below is matched as plain
    // text, and under Emscripten a terminal is present even when the
    // capture is a file (see the statistics case above).
    const std::vector<std::string_view> args{"--check", "--color=never"};
    CHECK(run_fmt_stdin(dir, ALIGNED_PROGRAM,
                        std::span<const std::string_view>(args)) == 0);
    CHECK(captured.text().find("Formatted 1 file") != std::string::npos);
  }
  {
    CapturedStdout captured(dir.join("dirty.txt"));
    CapturedStderr complaints(dir.join("dirty-err.txt"));
    CHECK(captured.ok());
    CHECK(complaints.ok());
    if (!captured.ok() || !complaints.ok()) {
      return;
    }
    const std::vector<std::string_view> args{"--check", "--color=never"};
    CHECK(run_fmt_stdin(dir, UNALIGNED_PROGRAM,
                        std::span<const std::string_view>(args)) ==
          static_cast<i32>(ResultCode::FmtNotClean));
    CHECK(complaints.text() == "error: <stdin> needs formatting\n");
    CHECK(captured.text().find("Failed    1 of 1 files  [<stdin>]") !=
          std::string::npos);
  }
}

TEST_CASE("fmt --stdin --diff shows the diff and still fails dirty") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_fmt_stdin_diff_");
  CapturedStdout captured(dir.join("captured.txt"));
  CHECK(captured.ok());
  if (!captured.ok()) {
    return;
  }
  const std::vector<std::string_view> args{"--diff"};
  CHECK(run_fmt_stdin(dir, UNALIGNED_PROGRAM,
                      std::span<const std::string_view>(args)) ==
        static_cast<i32>(ResultCode::FmtNotClean));
  const std::string shown = captured.text();
  CHECK(shown.find("--- <stdin>\n") != std::string::npos);
  CHECK(shown.find("-      ret 0\n") != std::string::npos);
  CHECK(shown.find("+  ret 0\n") != std::string::npos);
}

TEST_CASE("fmt --diff on a file shows its diff and writes nothing") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_fmt_diff_");
  const bool setup = write_all(dir, "one.al", UNALIGNED_PROGRAM);
  CHECK(setup);
  if (!setup) {
    return;
  }
  CapturedStdout captured(dir.join("captured.txt"));
  CHECK(captured.ok());
  if (!captured.ok()) {
    return;
  }
  const std::string file = dir.join("one.al");
  const std::vector<std::string_view> args{"--diff", file};
  CHECK(run_fmt_args(std::span<const std::string_view>(args)) ==
        static_cast<i32>(ResultCode::FmtNotClean));
  const std::string shown = captured.text();
  CHECK(shown.find("--- ") != std::string::npos);
  CHECK(shown.find("+  ret 0\n") != std::string::npos);
  CHECK(io::read_file(dir.join("one.al")) == UNALIGNED_PROGRAM);
}

TEST_CASE("fmt accepts an empty stdin as one clean file") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_fmt_stdin_empty_");
  CapturedStdout captured(dir.join("captured.txt"));
  CHECK(captured.ok());
  if (!captured.ok()) {
    return;
  }
  const std::vector<std::string_view> args{"--check", "--color=never"};
  CHECK(run_fmt_stdin(dir, "", std::span<const std::string_view>(args)) == 0);
  CHECK(captured.text().find("Formatted 1 file") != std::string::npos);
}

TEST_CASE("fmt over a package whose every source is excluded still answers") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_fmt_empty_pkg_");
  const bool setup =
      write_listing_package(dir, "proj", "\"main\"", ALIGNED_PROGRAM);
  CHECK(setup);
  if (!setup) {
    return;
  }
  CapturedStdout captured(dir.join("captured.txt"));
  CHECK(captured.ok());
  if (!captured.ok()) {
    return;
  }
  const std::vector<std::string_view> args{"--exclude", "main.al",
                                           "--color=never"};
  CHECK(run_fmt_with(dir, "proj", std::span<const std::string_view>(args)) ==
        0);
  CHECK(captured.text().find("Formatted 0 files") != std::string::npos);
}

TEST_CASE("fmt --exclude skips the files whose path ends with the suffix") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_fmt_exclude_");
  const bool setup = write_listing_package(dir, "proj", "\"main\", \"util\"",
                                           UNALIGNED_PROGRAM) &&
                     write_all(dir, "proj/util.al", UNALIGNED_PROGRAM);
  CHECK(setup);
  if (!setup) {
    return;
  }
  {
    SilencedOutput silenced;
    const std::vector<std::string_view> args{"--exclude", "util.al"};
    CHECK(run_fmt_with(dir, "proj", std::span<const std::string_view>(args)) ==
          0);
  }
  CHECK(io::read_file(dir.join("proj/main.al")) == ALIGNED_PROGRAM);
  CHECK(io::read_file(dir.join("proj/util.al")) == UNALIGNED_PROGRAM);
}

TEST_CASE("fmt reports a named file that does not exist") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_fmt_missing_");
  SilencedOutput silenced;
  const std::string missing = dir.join("missing.al");
  const std::vector<std::string_view> args{missing};
  CHECK(run_fmt_args(std::span<const std::string_view>(args)) ==
        static_cast<i32>(ResultCode::FmtFailed));
}

TEST_CASE("fmt formats every member of a project") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_fmt_project_");
  const bool setup =
      write_all(dir, "project/alcy.toml",
                "[project]\nname = \"demo\"\nlicense = \"\"\nowner = "
                "\"acme\"\npackages = [\"one\", \"two\"]\n") &&
      write_listing_package(dir, "project/one", "\"main\"",
                            UNALIGNED_PROGRAM) &&
      write_listing_package(dir, "project/two", "\"main\"", UNALIGNED_PROGRAM);
  CHECK(setup);
  if (!setup) {
    return;
  }
  {
    SilencedOutput silenced;
    const std::span<const std::string_view> none;
    CHECK(run_fmt_with(dir, "project", none) == 0);
  }
  CHECK(io::read_file(dir.join("project/one/main.al")) == ALIGNED_PROGRAM);
  CHECK(io::read_file(dir.join("project/two/main.al")) == ALIGNED_PROGRAM);
}

TEST_CASE("fmt over an empty project answers without work") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cli_fmt_empty_project_");
  const bool setup = write_all(
      dir, "project/alcy.toml",
      "[project]\nname = \"demo\"\nlicense = \"\"\nowner = \"acme\"\npackages "
      "= []\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  SilencedOutput silenced;
  const std::span<const std::string_view> none;
  CHECK(run_fmt_with(dir, "project", none) == 0);
}

namespace {

usize count_hunks(const std::string& diff) {
  usize count = 0;
  usize at = 0;
  while ((at = diff.find("@@ -", at)) != std::string::npos) {
    ++count;
    at += 4;
  }
  return count;
}

std::string numbered_lines(std::string_view prefix, usize count) {
  std::string out;
  for (usize i = 0; i < count; ++i) {
    out += prefix;
    out += std::to_string(i);
    out += '\n';
  }
  return out;
}

}  // namespace

TEST_CASE("a diff of equal layouts is empty") {
  CHECK(render_diff("a.al", "one\ntwo\n", "one\ntwo\n").empty());
  CHECK(render_diff("a.al", "", "").empty());
}

TEST_CASE("a diff carries three lines of context around its change") {
  const std::string diff = render_diff("a.al", "one\ntwo\nthree\nfour\nfive\n",
                                       "one\ntwo\nTHREE\nfour\nfive\n");
  CHECK(diff ==
        "--- a.al\n"
        "+++ a.al\n"
        "@@ -1,5 +1,5 @@\n"
        " one\n"
        " two\n"
        "-three\n"
        "+THREE\n"
        " four\n"
        " five\n");
}

TEST_CASE("changes far apart split into hunks, near ones merge") {
  const std::string far_old = numbered_lines("v", 20);
  std::string far_new = far_old;
  far_new.replace(far_new.find("v1\n"), 3, "x1\n");
  far_new.replace(far_new.find("v18\n"), 4, "x18\n");
  CHECK(count_hunks(render_diff("a.al", far_old, far_new)) == 2);

  std::string near_new = far_old;
  near_new.replace(near_new.find("v5\n"), 3, "x5\n");
  near_new.replace(near_new.find("v7\n"), 3, "x7\n");
  CHECK(count_hunks(render_diff("a.al", far_old, near_new)) == 1);
}

TEST_CASE("a change at either end clips its context") {
  const std::string diff =
      render_diff("a.al", "one\ntwo\nthree\n", "ONE\ntwo\nthree\n");
  CHECK(diff.find("@@ -1,3 +1,3 @@\n-") != std::string::npos);
  CHECK(diff.find("-one\n+ONE\n") != std::string::npos);
}

TEST_CASE("a large file's diff walks its diagonals instead of the table") {
  const std::string before = numbered_lines("v", 1100);
  std::string after = before;
  const usize line550 = after.find("v550\n");
  after.replace(line550, 5, "mid\n");
  const std::string diff = render_diff("big.al", before, after);
  CHECK(count_hunks(diff) == 1);
  CHECK(diff.find("-v550\n+mid\n") != std::string::npos);
  // The context stays near the change; the whole file is not quoted.
  CHECK(diff.find("-v0\n") == std::string::npos);
  CHECK(diff.find("@@ -548,7 +548,7 @@\n") != std::string::npos);
}

TEST_CASE("a layout rewritten wholesale falls back to one replacement") {
  const std::string before = numbered_lines("a", 1100);
  const std::string after = numbered_lines("b", 1100);
  const std::string diff = render_diff("big.al", before, after);
  CHECK(count_hunks(diff) == 1);
  CHECK(diff.find("@@ -1,1100 +1,1100 @@\n") != std::string::npos);
  CHECK(diff.find("-a0\n") != std::string::npos);
  CHECK(diff.find("+b1099\n") != std::string::npos);
}

}  // namespace cli
