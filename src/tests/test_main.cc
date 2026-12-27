// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <cstdio>
#include <ios>
#include <ostream>
#include <streambuf>

#include "config/build_config.h"
#include "fpag/base/numeric.h"
#include "fpag/debug/profiler/profile_scope.h"
#include "fpag/debug/signal_handler.h"
#include "fpag/debug/terminate_handler.h"
#include "fpag/term/console.h"
#include "tests/util/test_util.h"

#if BUILD_FLAG(IS_OS_WIN)
#include <io.h>
#else
#include <unistd.h>
#endif

#define DOCTEST_CONFIG_IMPLEMENT
#include "doctest/doctest.h"

namespace {

// The console the runner started with, duplicated aside before any test
// can replace the standard streams with a capture of its own. A test
// that captures stdout also captures doctest's failure reports written
// there - the report for the very failure the test provoked lands in
// the capture file and the run's log shows a verdict with no failure
// beside it. Pointing the reporter at the duplicated descriptor keeps
// every report on the console the captures came from. Emscripten has
// the POSIX descriptor calls, so the one path serves it too.
i32 console_fd = -1;

i32 duplicate_console() {
#if BUILD_FLAG(IS_OS_WIN)
  return ::_dup(1);
#else
  return ::dup(1);
#endif
}

isize write_console(const char* text, std::streamsize count) {
#if BUILD_FLAG(IS_OS_WIN)
  return ::_write(console_fd, text, static_cast<u32>(count));
#else
  return ::write(console_fd, text, static_cast<usize>(count));
#endif
}

class ConsoleBuf : public std::streambuf {
 protected:
  std::streamsize xsputn(const char* text, std::streamsize count) override {
    if (console_fd < 0 || count <= 0) {
      return count;
    }
    const isize wrote = write_console(text, count);
    return wrote == count ? count : static_cast<std::streamsize>(wrote);
  }

  int_type overflow(int_type character) override {
    if (console_fd < 0) {
      return character;
    }
    const char c = static_cast<char>(character);
    xsputn(&c, 1);
    return character;
  }
};

ConsoleBuf console_buf;
std::ostream console_stream(&console_buf);

}  // namespace

void init() {
  // Tests redirect stdout - a capture inside a test, a file on CI - and
  // a fully buffered stream carries pending doctest text across the
  // redirect: under wasm a report landed inside the next test's capture
  // file. Unbuffered keeps each report on the descriptor it was for.
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  term::register_console();
  debug::register_terminate_handler();
  debug::register_signal_handlers();
  tests::init_logger();
  console_fd = duplicate_console();
}

void clean_up() {
  // noop
}

i32 main(i32 argc, char** argv) {
  init();

  doctest::Context context;

  context.applyCommandLine(argc, argv);
  context.setCout(&console_stream);
#if BUILD_FLAG(IS_OS_ASMJS)
  // The wasm test suite runs under bun with its output captured into a CI
  // log. doctest still thinks it owns a terminal there and its reporter
  // writes bare ANSI resets, which read as empty lines in the log.
  context.setOption("no-colors", true);
#endif

  i32 result = 0;
  {
    PROFILE_SCOPE("run all tests");
    result = context.run();
  }

  if (context.shouldExit()) {
    clean_up();
    return result;
  }

  clean_up();

  return result;
}

