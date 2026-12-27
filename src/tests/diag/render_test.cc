// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "diag/render.h"

#include <optional>
#include <string>
#include <string_view>

#include "diag/bag.h"
#include "diag/diagnostic.h"
#include "diag/origin.h"
#include "diag/span.h"
#include "diag/stage.h"
#include "doctest/doctest.h"
#include "fmt/format.h"
#include "fpag/base/numeric.h"
#include "fpag/mem/arena.h"
#include "fpag/term/style.h"
#include "i18n/language.h"

namespace diag {

namespace {

constexpr std::string_view SRC = "x := foo(1, 2)\ny := 2\n";
// Two wide lines for the column tests: a multi-byte character and a
// tab, each of which a byte column would misplace.
constexpr std::string_view WIDE_SRC = "  s := \"\xe6\x97\xa5\xe6\x9c\xac\" @";
constexpr std::string_view TABBED_SRC = "fn f() {\n\tx := @\n}\n";
constexpr std::string_view MULTILINE_SRC =
    "fn f() {\n"
    "  first\n"
    "  second\n"
    "  third\n"
    "  fourth\n"
    "  fifth\n"
    "  sixth\n"
    "  seventh\n"
    "  eighth\n"
    "  ninth\n"
    "}\n";
constexpr std::string_view MAPPED_SRC = "x := @\n";
// A declaration every few lines apart, so a diagnostic spanning one
// pair leaves a gap whose size the renderer decides how to print.
constexpr std::string_view GAPPED_SRC =
    "a := 1\n"
    "b := 2\n"
    "c := 3\n"
    "d := 4\n"
    "e := 5\n"
    "f := 6\n"
    "g := 7\n"
    "h := 8\n";
// A tab after text: it starts at column 3 and the `@` follows at the
// next stop, column 5.
constexpr std::string_view MIDTAB_SRC = "ab\t@\n";
// A tab after a multibyte character: that character is one column, so
// the tab starts at column 11 and the `@` follows at column 13.
constexpr std::string_view WIDE_TAB_SRC = "  s := \"\xC3\xA9\"\t@\n";
// A line long enough that printing it whole would bury the message it
// belongs to; the `@` sits four hundred characters from either end. A
// function-local static keeps the view it is rendered through valid.
std::string_view long_src() {
  static std::string text =
      "x = " + std::string(400, 'a') + " @" + std::string(400, 'b') + "\n";
  return text;
}

std::optional<SourceText> fetch_source(u32 file, const void*) {
  if (file == 3) {
    return SourceText{"main.al", SRC};
  }
  if (file == 4) {
    return SourceText{"wide.al", WIDE_SRC};
  }
  if (file == 5) {
    return SourceText{"tabbed.al", TABBED_SRC};
  }
  if (file == 6) {
    return SourceText{"long.al", long_src()};
  }
  if (file == 7) {
    return SourceText{"midtab.al", MIDTAB_SRC};
  }
  if (file == 8) {
    return SourceText{"widetab.al", WIDE_TAB_SRC};
  }
  if (file == 9) {
    return SourceText{"multi.al", MULTILINE_SRC};
  }
  if (file == 10) {
    return SourceText{"/work/project/src/main.al", MAPPED_SRC, true};
  }
  if (file == 11) {
    return SourceText{"gapped.al", GAPPED_SRC};
  }
  return std::nullopt;
}

std::string render_str(const Diagnostic& diag,
                       const RenderOptions& options = {},
                       SourceFetch fetch = fetch_source) {
  fmt::memory_buffer out;
  render(diag, out, options, fetch, nullptr);
  return std::string(out.data(), out.size());
}

std::string strip_ansi(std::string_view text) {
  std::string out;
  for (usize i = 0; i < text.size();) {
    if (text[i] == '\x1b' && i + 1 < text.size() && text[i + 1] == '[') {
      const usize end = text.find('m', i + 2);
      if (end != std::string_view::npos) {
        i = end + 1;
        continue;
      }
    }
    out.push_back(text[i++]);
  }
  return out;
}

struct BagFixture {
  mem::Arena arena;
  DiagBag bag{arena, i18n::Language::EnUs};

  BagFixture() { arena.reserve(1u << 20); }
};

}  // namespace

TEST_CASE("Render without source") {
  BagFixture f;
  const u32 i = f.bag.emit_untranslated(Severity::Error, Stage::Lexer, 7,
                                        "broken {}", "thing");
  CHECK(render_str(*f.bag.at(i)) == "error[EA007]: broken thing\n");

  const u32 j =
      f.bag.emit_untranslated(Severity::Warning, Stage::Lexer, 8, "shaky");
  CHECK(render_str(*f.bag.at(j)) == "warning[WA008]: shaky\n");
}

// A message from outside a check area has no code to show, so the marker
// is the word alone. Every severity takes the same shape.
TEST_CASE("Render without a code omits the bracket") {
  const Diagnostic coded{.severity = Severity::Error,
                         .code = Code{Stage::Lexer, 7},
                         .check_name = {},
                         .message = "has a code",
                         .has_primary = false};
  CHECK(render_str(coded) == "error[EA007]: has a code\n");

  const Diagnostic uncoded{.severity = Severity::Error,
                           .code = std::nullopt,
                           .check_name = {},
                           .message = "has none",
                           .has_primary = false};
  CHECK(render_str(uncoded) == "error: has none\n");

  const Diagnostic warned{.severity = Severity::Warning,
                          .code = std::nullopt,
                          .check_name = {},
                          .message = "hmm",
                          .has_primary = false};
  CHECK(render_str(warned) == "warning: hmm\n");

  const Diagnostic noted{.severity = Severity::Note,
                         .code = std::nullopt,
                         .check_name = {},
                         .message = "fyi",
                         .has_primary = false};
  CHECK(render_str(noted) == "note: fyi\n");
}

TEST_CASE("Render with source snippet") {
  BagFixture f;
  const u32 i = f.bag.emit_untranslated(
      Severity::Error, Stage::Lexer, 1,
      Span{.file = 3, .offset = 5, .length = 3}, "bad call");
  CHECK(render_str(*f.bag.at(i)) ==
        "error[EA001]: bad call\n"
        " --> main.al:1:6\n"
        "  |\n"
        "1 | x := foo(1, 2)\n"
        "  |      ^^^\n"
        "  |\n");
}

TEST_CASE("Render clips multi-line spans and rejects out-of-range offsets") {
  BagFixture f;
  // The span ends at the line break, so only line 1 is underlined.
  const u32 i = f.bag.emit_untranslated(
      Severity::Error, Stage::Lexer, 1,
      Span{.file = 3, .offset = 5, .length = 9}, "bad call");
  CHECK(render_str(*f.bag.at(i)) ==
        "error[EA001]: bad call\n"
        " --> main.al:1:6\n"
        "  |\n"
        "1 | x := foo(1, 2)\n"
        "  |      ^^^^^^^^^\n"
        "  |\n");

  // An offset past the end of the file is an invalid span: render the
  // raw offset rather than a fabricated line/column.
  const u32 j = f.bag.emit_untranslated(
      Severity::Error, Stage::Lexer, 2,
      Span{.file = 3, .offset = 1000, .length = 2}, "past the end");
  const std::string rendered = render_str(*f.bag.at(j));
  CHECK(rendered.find(" --> main.al:1000\n") != std::string::npos);
  CHECK(rendered.find("\n1 | ") == std::string::npos);
}

TEST_CASE("Render secondary labels") {
  BagFixture f;
  const u32 i = f.bag.emit_untranslated(
      Severity::Error, Stage::Lexer, 1,
      Span{.file = 3, .offset = 5, .length = 3}, "bad call");
  CHECK(f.bag.label(i, {{{.file = 3, .offset = 15, .length = 1}, "used here"}})
            .is_ok());
  CHECK(render_str(*f.bag.at(i)) ==
        "error[EA001]: bad call\n"
        " --> main.al:1:6\n"
        "  |\n"
        "1 | x := foo(1, 2)\n"
        "  |      ^^^\n"
        "2 | y := 2\n"
        "  | - used here\n"
        "  |\n");
}

TEST_CASE("Label rejects an index that names no diagnostic") {
  BagFixture f;
  const u32 i =
      f.bag.emit_untranslated(Severity::Error, Stage::Lexer, 1, "broken");
  CHECK(f.bag.label(i, {}).is_ok());
  CHECK(f.bag.label(i + 1, {{{.file = 3, .offset = 1, .length = 1}, "nope"}})
            .is_err());
  CHECK(f.bag.at(i + 1) == nullptr);
}

TEST_CASE("Render unknown file") {
  BagFixture f;
  const u32 i = f.bag.emit_untranslated(
      Severity::Error, Stage::Lexer, 1,
      Span{.file = 42, .offset = 8, .length = 3}, "bad call");
  CHECK(render_str(*f.bag.at(i)) ==
        "error[EA001]: bad call\n"
        " --> [unknown file]:8\n");
}

TEST_CASE("Render colorizes diagnostic elements") {
  BagFixture f;
  DiagnosticBuilder builder = f.bag.build_untranslated(
      Severity::Error, Stage::Lexer, 1,
      Span{.file = 3, .offset = 5, .length = 3}, "bad call");
  builder.related(Span{.file = 3, .offset = 14, .length = 1}, "used here")
      .note("read this");
  const u32 i = builder.emit();

  const std::string colored = render_str(*f.bag.at(i), {.color = true});
  CHECK(colored.find(term::BOLD) != std::string::npos);
  CHECK(colored.find(term::FG_RED) != std::string::npos);
  CHECK(colored.find(term::FG_CYAN) != std::string::npos);
  CHECK(colored.find(term::FG_BLUE) != std::string::npos);
  CHECK(colored.find("\x1b[38;2;") == std::string::npos);
  CHECK(colored.find("bad call\n") != std::string::npos);
  CHECK(strip_ansi(colored) == render_str(*f.bag.at(i)));
  CHECK(colored.find(" = " + std::string(term::BOLD) +
                     std::string(term::FG_CYAN) + "note" +
                     std::string(term::RESET)) != std::string::npos);
}

TEST_CASE("Render uses severity-specific colors") {
  BagFixture f;
  const u32 error =
      f.bag.emit_untranslated(Severity::Error, Stage::Lexer, 1, "error");
  const u32 warning =
      f.bag.emit_untranslated(Severity::Warning, Stage::Lexer, 2, "warning");
  const u32 note =
      f.bag.emit_untranslated(Severity::Note, Stage::Lexer, 3, "note");

  const std::string error_text = render_str(*f.bag.at(error), {.color = true});
  const std::string warning_text =
      render_str(*f.bag.at(warning), {.color = true});
  const std::string note_text = render_str(*f.bag.at(note), {.color = true});
  CHECK(error_text.find(term::FG_RED) != std::string::npos);
  CHECK(warning_text.find(term::FG_YELLOW) != std::string::npos);
  CHECK(note_text.find(term::FG_CYAN) != std::string::npos);
  CHECK(error_text.find("\x1b[38;5;") == std::string::npos);
  CHECK(warning_text.find("\x1b[38;5;") == std::string::npos);
  CHECK(note_text.find("\x1b[38;5;") == std::string::npos);
}

TEST_CASE("Render counts columns in characters, not bytes") {
  // The `@` is display column 13 but byte offset 16, so a byte column
  // would put the caret three columns to its right.
  BagFixture f;
  const u32 i = f.bag.emit_untranslated(
      Severity::Error, Stage::Lexer, 1,
      Span{.file = 4, .offset = 16, .length = 1}, "bad");
  CHECK(render_str(*f.bag.at(i)) ==
        "error[EA001]: bad\n"
        " --> wide.al:1:13\n"
        "  |\n"
        "1 |   s := \"\xe6\x97\xa5\xe6\x9c\xac\" @\n"
        "  |               ^\n"
        "  |\n");
}

TEST_CASE("Render expands tabs so the caret lands under its character") {
  // The leading tab becomes four spaces, so the `@` is column 10.
  BagFixture f;
  const u32 i = f.bag.emit_untranslated(
      Severity::Error, Stage::Lexer, 1,
      Span{.file = 5, .offset = 15, .length = 1}, "bad");
  CHECK(render_str(*f.bag.at(i)) ==
        "error[EA001]: bad\n"
        " --> tabbed.al:2:7\n"
        "  |\n"
        "2 |     x := @\n"
        "  |          ^\n"
        "  |\n");
}

TEST_CASE("Render expands a mid-line tab by the distance to its stop") {
  // The tab starts at column 3 and advances two columns, so the `@` is
  // column 5 and the caret lands under it.
  BagFixture f;
  const u32 i =
      f.bag.emit_untranslated(Severity::Error, Stage::Lexer, 1,
                              Span{.file = 7, .offset = 3, .length = 1}, "bad");
  CHECK(render_str(*f.bag.at(i)) ==
        "error[EA001]: bad\n"
        " --> midtab.al:1:4\n"
        "  |\n"
        "1 | ab  @\n"
        "  |     ^\n"
        "  |\n");
}

TEST_CASE("Render expands a tab after a multibyte character") {
  // The multibyte character occupies one column, so the tab at column 11
  // advances to column 13 and the `@` lands there. Counting its
  // continuation byte too made the tab emit one space instead of two,
  // leaving the caret one column past the character.
  BagFixture f;
  const u32 i = f.bag.emit_untranslated(
      Severity::Error, Stage::Lexer, 1,
      Span{.file = 8, .offset = 12, .length = 1}, "bad");
  CHECK(render_str(*f.bag.at(i)) ==
        "error[EA001]: bad\n"
        " --> widetab.al:1:12\n"
        "  |\n"
        "1 |   s := \"\xC3\xA9\"  @\n"
        "  |             ^\n"
        "  |\n");
}

TEST_CASE("Render windows a line too long to print whole") {
  // The snippet shows part of the line, cut on both sides, and the
  // caret still lands under its character.
  BagFixture f;
  const u32 i = f.bag.emit_untranslated(
      Severity::Error, Stage::Lexer, 1,
      Span{.file = 6, .offset = 405, .length = 1}, "bad");
  const std::string rendered = render_str(*f.bag.at(i));
  const usize snippet_at = rendered.find("1 | ");
  const usize caret_at = rendered.rfind("  | ");
  CHECK(snippet_at != std::string::npos);
  CHECK(caret_at != std::string::npos);
  if (snippet_at == std::string::npos || caret_at == std::string::npos) {
    return;
  }
  const usize at_col = rendered.find('@', snippet_at) - snippet_at;
  const usize caret_col = rendered.find('^', caret_at) - caret_at;
  CHECK(at_col == caret_col);
  // Cut on both sides: an ellipsis before the caret and the line
  // bounded rather than the four hundred characters either way.
  CHECK(rendered.find("...", snippet_at) < snippet_at + at_col);
  CHECK(rendered.size() < 400);
}

TEST_CASE("Render bounds a multi-line span without dropping its endpoints") {
  BagFixture f;
  const usize begin = MULTILINE_SRC.find("first");
  const usize end =
      MULTILINE_SRC.find("ninth") + std::string_view("ninth").size();
  const u32 i =
      f.bag.emit_untranslated(Severity::Error, Stage::Parser, 1,
                              Span{.file = 9,
                                   .offset = static_cast<u32>(begin),
                                   .length = static_cast<u32>(end - begin)},
                              "bad block");
  const std::string rendered = render_str(*f.bag.at(i));
  CHECK(rendered.find("first") != std::string::npos);
  CHECK(rendered.find("ninth") != std::string::npos);
  CHECK(rendered.find("  | ...\n") != std::string::npos);
  CHECK(rendered.find("fifth") == std::string::npos);
}

TEST_CASE("Render prints a small gap between annotations as context") {
  BagFixture f;
  DiagnosticBuilder builder = f.bag.build_untranslated(
      Severity::Error, Stage::Analyzer, 1,
      Span{.file = 11, .offset = 0, .length = 1}, "bad");
  // Line 3, leaving line 2 between the two annotated lines.
  builder.related(Span{.file = 11, .offset = 14, .length = 1}, "also bad");
  const u32 i = builder.emit();
  CHECK(render_str(*f.bag.at(i)) ==
        "error[EC001]: bad\n"
        " --> gapped.al:1:1\n"
        "  |\n"
        "1 | a := 1\n"
        "  | ^\n"
        "2 | b := 2\n"
        "3 | c := 3\n"
        "  | - also bad\n"
        "  |\n");
}

TEST_CASE("Render prints two gap lines as context and omits three") {
  BagFixture f;
  DiagnosticBuilder two = f.bag.build_untranslated(
      Severity::Error, Stage::Analyzer, 1,
      Span{.file = 11, .offset = 0, .length = 1}, "bad");
  // Line 4 leaves lines 2 and 3 between: the limit of context.
  two.related(Span{.file = 11, .offset = 21, .length = 1}, "also bad");
  const u32 i = two.emit();
  const std::string small = render_str(*f.bag.at(i));
  CHECK(small.find("2 | b := 2\n") != std::string::npos);
  CHECK(small.find("3 | c := 3\n") != std::string::npos);
  CHECK(small.find(" ...") == std::string::npos);

  DiagnosticBuilder three = f.bag.build_untranslated(
      Severity::Error, Stage::Analyzer, 1,
      Span{.file = 11, .offset = 0, .length = 1}, "bad");
  // Line 5 leaves lines 2, 3 and 4: one past the limit, omitted.
  three.related(Span{.file = 11, .offset = 28, .length = 1}, "also bad");
  const u32 j = three.emit();
  const std::string large = render_str(*f.bag.at(j));
  CHECK(large.find(" ...\n") != std::string::npos);
  CHECK(large.find("b := 2") == std::string::npos);
  CHECK(large.find("5 | e := 5\n") != std::string::npos);
}

TEST_CASE("Render merges labels on one source line") {
  BagFixture f;
  DiagnosticBuilder builder = f.bag.build_untranslated(
      Severity::Error, Stage::Analyzer, 1,
      Span{.file = 3, .offset = 5, .length = 3}, "bad call");
  builder.related(Span{.file = 3, .offset = 6, .length = 1}, "inner");
  const u32 i = builder.emit();
  const std::string rendered = render_str(*f.bag.at(i));
  CHECK(rendered.find("1 | x := foo(1, 2)") ==
        rendered.rfind("1 | x := foo(1, 2)"));
  CHECK(rendered.find("^^^") != std::string::npos);
  CHECK(rendered.find("- inner") != std::string::npos);
}

TEST_CASE("Render shows a suggestion preview") {
  BagFixture f;
  DiagnosticBuilder builder = f.bag.build_untranslated(
      Severity::Warning, Stage::Lint, 1,
      Span{.file = 3, .offset = 5, .length = 3}, "bad call");
  builder.suggestion(
      Suggestion{.message = "use bar",
                 .kind = FixKind::QuickFix,
                 .applicability = Applicability::MachineApplicable},
      {TextEdit{Span{.file = 3, .offset = 5, .length = 3}, "bar"}});
  const u32 i = builder.emit();
  const std::string rendered = render_str(*f.bag.at(i));
  CHECK(rendered.find(" = help: use bar\n") != std::string::npos);
  CHECK(rendered.find("1 | x := bar(1, 2)") != std::string::npos);
}

TEST_CASE("Render reports incomplete context") {
  Diagnostic diagnostic = message(Severity::Error, "bad");
  diagnostic.incomplete = true;
  const std::string rendered = render_str(diagnostic);
  CHECK(rendered.find("additional context could not be stored") !=
        std::string::npos);
}

TEST_CASE("Render uses an explicit path base for mapped files") {
  BagFixture f;
  const u32 i = f.bag.emit_untranslated(
      Severity::Error, Stage::Lexer, 1,
      Span{.file = 10, .offset = 5, .length = 1}, "bad");
  const std::string rendered =
      render_str(*f.bag.at(i), {.path_base = "/work/project"});
  CHECK(rendered.find(" --> src/main.al:1:6\n") != std::string::npos);
  CHECK(rendered.find("/work/project") == std::string::npos);
}

TEST_CASE("Render displays non-source origins") {
  BagFixture f;
  DiagnosticBuilder builder =
      f.bag.build_untranslated(Severity::Error, Stage::Pipeline, 1, "bad flag");
  builder.primary(argument_origin(3, "--backend=invalid"));
  const u32 i = builder.emit();
  CHECK(render_str(*f.bag.at(i)).find(" --> argv[3]: --backend=invalid\n") !=
        std::string::npos);

  DiagnosticBuilder path_builder = f.bag.build_untranslated(
      Severity::Error, Stage::Pipeline, 2, "write failed");
  path_builder.primary(
      path_origin("/tmp/output", PathOperation::Write,
                  IoError{.kind = IoErrorKind::PermissionDenied,
                          .system_message = "permission denied"}));
  const u32 j = path_builder.emit();
  const std::string path = render_str(*f.bag.at(j));
  CHECK(path.find(" --> path: /tmp/output\n") != std::string::npos);
  CHECK(path.find(" = operation: write\n") != std::string::npos);
  CHECK(path.find(" = cause: permission denied\n") != std::string::npos);
}

TEST_CASE("Render resolves configuration and process origins") {
  BagFixture f;
  DiagnosticBuilder configured = f.bag.build_untranslated(
      Severity::Error, Stage::Pipeline, 3, "unsupported");
  configured.primary(configuration_origin(ConfigurationField::Backend,
                                          SelectionReason::Default));
  const u32 i = configured.emit();
  RenderOptions options;
  options.configuration.backend = "direct";
  CHECK(render_str(*f.bag.at(i), options)
            .find(" = configuration: backend=direct (default)\n") !=
        std::string::npos);

  ProcessOrigin process;
  process.tool = "linker";
  process.status = ProcessStatus::Exit;
  process.status_code = 1;
  process.has_status_code = true;
  process.output_path = "/tmp/app";
  process.standard_error = CapturedOutput{.prefix = "first\n",
                                          .suffix = "last\n",
                                          .total_bytes = 100,
                                          .truncated = true};
  DiagnosticBuilder linked = f.bag.build_untranslated(
      Severity::Error, Stage::Pipeline, 4, "link failed");
  linked.primary(process_origin(process));
  const u32 j = linked.emit();
  const std::string rendered = render_str(*f.bag.at(j));
  CHECK(rendered.find(" --> process: linker (exit code 1)\n") !=
        std::string::npos);
  CHECK(rendered.find(" = output: /tmp/app\n") != std::string::npos);
  CHECK(rendered.find("first\n") != std::string::npos);
  CHECK(rendered.find("last\n") != std::string::npos);
  CHECK(rendered.find("89 bytes of output omitted") != std::string::npos);
}

TEST_CASE("Same-line labels share one marker row") {
  BagFixture f;
  const u32 i = f.bag.emit_untranslated(
      Severity::Error, Stage::Lexer, 1,
      Span{.file = 3, .offset = 5, .length = 3}, "bad call");
  CHECK(f.bag.label(i, {{{.file = 3, .offset = 12, .length = 1}, "used"}})
            .is_ok());
  CHECK(render_str(*f.bag.at(i)) ==
        "error[EA001]: bad call\n"
        " --> main.al:1:6\n"
        "  |\n"
        "1 | x := foo(1, 2)\n"
        "  |      ^^^    - used\n"
        "  |\n");
}

TEST_CASE("An overlapping same-line label goes on its own row") {
  BagFixture f;
  const u32 i = f.bag.emit_untranslated(
      Severity::Error, Stage::Lexer, 1,
      Span{.file = 3, .offset = 5, .length = 4}, "bad call");
  CHECK(f.bag.label(i, {{{.file = 3, .offset = 7, .length = 2}, "inside"}})
            .is_ok());
  CHECK(render_str(*f.bag.at(i)) ==
        "error[EA001]: bad call\n"
        " --> main.al:1:6\n"
        "  |\n"
        "1 | x := foo(1, 2)\n"
        "  |      ^^^^\n"
        "  |        -- inside\n"
        "  |\n");
}

TEST_CASE("Labels sort by source position, not by role") {
  BagFixture f;
  const u32 i = f.bag.emit_untranslated(
      Severity::Error, Stage::Lexer, 1,
      Span{.file = 3, .offset = 12, .length = 1}, "bad call");
  CHECK(f.bag.label(i, {{{.file = 3, .offset = 5, .length = 3}, "earlier"}})
            .is_ok());
  const std::string rendered = render_str(*f.bag.at(i));
  const usize secondary = rendered.find("earlier");
  CHECK(secondary != std::string::npos);
  CHECK(rendered ==
        "error[EA001]: bad call\n"
        " --> main.al:1:13\n"
        "  |\n"
        "1 | x := foo(1, 2)\n"
        "  |      ---    ^ earlier\n"
        "  |\n");
}

TEST_CASE("A suggestion with edits on one line previews them together") {
  BagFixture f;
  DiagnosticBuilder builder = f.bag.build_untranslated(
      Severity::Warning, Stage::Lint, 1,
      Span{.file = 3, .offset = 5, .length = 3}, "bad call");
  builder.suggestion(
      Suggestion{.message = "use bar and three",
                 .kind = FixKind::QuickFix,
                 .applicability = Applicability::MachineApplicable},
      {TextEdit{Span{.file = 3, .offset = 12, .length = 1}, "3"},
       TextEdit{Span{.file = 3, .offset = 5, .length = 3}, "bar"}});
  const u32 i = builder.emit();
  const std::string rendered = render_str(*f.bag.at(i));
  CHECK(rendered.find("1 | x := bar(1, 3)") != std::string::npos);
  CHECK(rendered.find(" = edit:") == std::string::npos);
}

TEST_CASE("A suggestion with edits on two lines previews each line") {
  BagFixture f;
  DiagnosticBuilder builder = f.bag.build_untranslated(
      Severity::Warning, Stage::Lint, 1,
      Span{.file = 3, .offset = 5, .length = 3}, "bad call");
  builder.suggestion(
      Suggestion{.message = "rename both",
                 .kind = FixKind::QuickFix,
                 .applicability = Applicability::MachineApplicable},
      {TextEdit{Span{.file = 3, .offset = 5, .length = 3}, "bar"},
       TextEdit{Span{.file = 3, .offset = 15, .length = 1}, "w"}});
  const u32 i = builder.emit();
  const std::string rendered = render_str(*f.bag.at(i));
  CHECK(rendered.find(" --> main.al:1:6") != std::string::npos);
  CHECK(rendered.find("1 | x := bar(1, 2)") != std::string::npos);
  CHECK(rendered.find(" --> main.al:2:1") != std::string::npos);
  CHECK(rendered.find("2 | w := 2") != std::string::npos);
  CHECK(rendered.find(" = edit:") == std::string::npos);
}

TEST_CASE(
    "A suggestion with a multi-line replacement falls back to locations") {
  BagFixture f;
  DiagnosticBuilder builder = f.bag.build_untranslated(
      Severity::Warning, Stage::Lint, 1,
      Span{.file = 3, .offset = 5, .length = 3}, "bad call");
  builder.suggestion(
      Suggestion{.message = "split the call",
                 .kind = FixKind::QuickFix,
                 .applicability = Applicability::MaybeIncorrect},
      {TextEdit{Span{.file = 3, .offset = 5, .length = 3}, "bar(\n  1\n)"}});
  const u32 i = builder.emit();
  const std::string rendered = render_str(*f.bag.at(i));
  CHECK(rendered.find(" = edit: main.al:1:6") != std::string::npos);
  CHECK(rendered.find("1 | x := bar(") == std::string::npos);
}

TEST_CASE("A suggestion with two oversized edits falls back to locations") {
  BagFixture f;
  const std::string long_replacement(300, 'x');
  DiagnosticBuilder builder = f.bag.build_untranslated(
      Severity::Warning, Stage::Lint, 1,
      Span{.file = 3, .offset = 5, .length = 3}, "bad call");
  builder.suggestion(
      Suggestion{.message = "rewrite",
                 .kind = FixKind::QuickFix,
                 .applicability = Applicability::MaybeIncorrect},
      {TextEdit{Span{.file = 3, .offset = 5, .length = 3}, long_replacement},
       TextEdit{Span{.file = 3, .offset = 15, .length = 1}, "q"}});
  const u32 i = builder.emit();
  const std::string rendered = render_str(*f.bag.at(i));
  CHECK(rendered.find(" = edit: main.al:1:6") != std::string::npos);
  CHECK(rendered.find(" = edit: main.al:2:1") != std::string::npos);
  CHECK(rendered.find(long_replacement) == std::string::npos);
}

TEST_CASE("A machine-applicable single-edit fix advertises the fixer") {
  BagFixture f;
  DiagnosticBuilder builder = f.bag.build_untranslated(
      Severity::Warning, Stage::Lint, 1,
      Span{.file = 3, .offset = 5, .length = 3}, "bad call");
  builder.suggestion(
      Suggestion{.message = "use bar",
                 .kind = FixKind::QuickFix,
                 .applicability = Applicability::MachineApplicable},
      {TextEdit{Span{.file = 3, .offset = 5, .length = 3}, "bar"}});
  const u32 i = builder.emit();
  const std::string rendered = render_str(*f.bag.at(i));
  CHECK(rendered.find(" = note: apply with alcy lint --fix\n") !=
        std::string::npos);
}

TEST_CASE("A maybe-incorrect fix does not advertise the fixer") {
  BagFixture f;
  DiagnosticBuilder builder = f.bag.build_untranslated(
      Severity::Warning, Stage::Lint, 1,
      Span{.file = 3, .offset = 5, .length = 3}, "bad call");
  builder.suggestion(
      Suggestion{.message = "use bar",
                 .kind = FixKind::QuickFix,
                 .applicability = Applicability::MaybeIncorrect},
      {TextEdit{Span{.file = 3, .offset = 5, .length = 3}, "bar"}});
  const u32 i = builder.emit();
  const std::string rendered = render_str(*f.bag.at(i));
  CHECK(rendered.find("alcy lint --fix") == std::string::npos);
}

TEST_CASE("A machine-applicable multi-edit fix advertises the fixer") {
  BagFixture f;
  DiagnosticBuilder builder = f.bag.build_untranslated(
      Severity::Warning, Stage::Lint, 1,
      Span{.file = 3, .offset = 5, .length = 3}, "bad call");
  builder.suggestion(
      Suggestion{.message = "use bar and three",
                 .kind = FixKind::QuickFix,
                 .applicability = Applicability::MachineApplicable},
      {TextEdit{Span{.file = 3, .offset = 5, .length = 3}, "bar"},
       TextEdit{Span{.file = 3, .offset = 12, .length = 1}, "3"}});
  const u32 i = builder.emit();
  const std::string rendered = render_str(*f.bag.at(i));
  CHECK(rendered.find(" = note: apply with alcy lint --fix\n") !=
        std::string::npos);
}

TEST_CASE("A grouped diagnostic renders one snippet with every span") {
  BagFixture f;
  DiagnosticBuilder builder = f.bag.build_untranslated(
      Severity::Warning, Stage::Lint, 1,
      Span{.file = 3, .offset = 5, .length = 3}, "unused imports: foo, y");
  builder.related(Span{.file = 3, .offset = 15, .length = 1}, "unused import",
                  diag::AnnotationRole::Peer);
  builder.suggestion(
      Suggestion{.message = "remove the unused imports",
                 .kind = FixKind::QuickFix,
                 .applicability = Applicability::MachineApplicable},
      {TextEdit{Span{.file = 3, .offset = 0, .length = 15}, ""},
       TextEdit{Span{.file = 3, .offset = 15, .length = 7}, ""}});
  const u32 i = builder.emit();
  // The primary span carries the label the related spans carry, so the
  // caret line reads the same way they do.
  CHECK(f.bag.label_primary(i, "unused import").is_ok());
  const std::string rendered = render_str(*f.bag.at(i));
  // The header names every finding once, and the two spans share the
  // one snippet: both lines stand inside one gutter box, each marker
  // carrying its label.
  CHECK(rendered.find("unused imports: foo, y") != std::string::npos);
  CHECK(rendered.find("1 | x := foo(1, 2)") != std::string::npos);
  CHECK(rendered.find("  |      ^^^ unused import\n") != std::string::npos);
  CHECK(rendered.find("2 | y := 2\n  | ^ unused import\n") !=
        std::string::npos);
  // No bare gutter between the lines: one opens the snippet, one
  // closes it.
  CHECK(rendered.find("unused import\n2 | ") != std::string::npos);
  CHECK(rendered.find("^ unused import\n  |\n") != std::string::npos);
  // Both edits remove whole lines inside the spans the snippet marks,
  // so a location list would only repeat what the reader has seen.
  CHECK(rendered.find(" = edit:") == std::string::npos);
  CHECK(rendered.find(" = help: remove the unused imports\n") !=
        std::string::npos);
  CHECK(rendered.find(" = note: apply with alcy lint --fix\n") !=
        std::string::npos);
}

TEST_CASE("Inline markup is consumed without color") {
  const Diagnostic diagnostic{.severity = Severity::Error,
                              .code = std::nullopt,
                              .check_name = {},
                              .message = "write `x` with **care** and *mercy*",
                              .has_primary = false};
  CHECK(render_str(diagnostic) == "error: write x with care and mercy\n");
}

TEST_CASE("Inline markup styles spans with color") {
  const Diagnostic diagnostic{.severity = Severity::Error,
                              .code = std::nullopt,
                              .check_name = {},
                              .message = "write `x` with **care** and *mercy*",
                              .has_primary = false};
  const std::string colored = render_str(diagnostic, {.color = true});
  CHECK(colored.find(std::string(term::FG_CYAN) + "x" + term::RESET) !=
        std::string::npos);
  CHECK(colored.find(std::string(term::BOLD) + "care" + term::RESET) !=
        std::string::npos);
  CHECK(colored.find(std::string(term::ITALIC) + "mercy" + term::RESET) !=
        std::string::npos);
  CHECK(colored.find('`') == std::string::npos);
}

TEST_CASE("Inline markup leaves unmatched markers as literal text") {
  const Diagnostic diagnostic{.severity = Severity::Error,
                              .code = std::nullopt,
                              .check_name = {},
                              .message = "stray ` backtick * asterisk",
                              .has_primary = false};
  CHECK(render_str(diagnostic) == "error: stray ` backtick * asterisk\n");
}

TEST_CASE("Inline markup inside a code span stays literal") {
  const Diagnostic diagnostic{.severity = Severity::Error,
                              .code = std::nullopt,
                              .check_name = {},
                              .message = "write `**not strong**` out",
                              .has_primary = false};
  CHECK(render_str(diagnostic) == "error: write **not strong** out\n");
}

TEST_CASE("Inline markup applies to notes and suggestions") {
  BagFixture f;
  DiagnosticBuilder builder = f.bag.build_untranslated(
      Severity::Warning, Stage::Lint, 1, "call the `check` path");
  builder.note("prefer **always** passing `--fix`");
  const u32 i = builder.emit();
  const std::string rendered = render_str(*f.bag.at(i));
  CHECK(rendered.find("error") == std::string::npos);
  CHECK(rendered.find("call the check path\n") != std::string::npos);
  CHECK(rendered.find("prefer always passing --fix\n") != std::string::npos);
}

}  // namespace diag
