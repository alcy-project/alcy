// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "cli/output.h"

#include <string>
#include <string_view>
#include <utility>

#include "cli/logger.h"
#include "diag/bag.h"
#include "diag/diagnostic.h"
#include "diag/render.h"
#include "diag/stage.h"
#include "doctest/doctest.h"
#include "fpag/base/numeric.h"
#include "fpag/mem/arena.h"
#include "i18n/language.h"
#include "source/source.h"

namespace cli {

namespace {

Envelope built(std::string path, u64 bytes, u64 wall_ns) {
  Envelope envelope;
  envelope.command = "build";
  envelope.status = Status::Ok;
  envelope.outcome = Outcome::Built;
  envelope.output_path = std::move(path);
  envelope.output_bytes = bytes;
  envelope.wall_ns = wall_ns;
  envelope.receipt_kind = ReceiptKind::Build;
  envelope.profile_name = "debug";
  return envelope;
}

std::string text(const Envelope& envelope, bool color = false) {
  return render_result(envelope, diag::RenderOptions{.color = color});
}

std::string complaints(const Envelope& envelope, bool color = false) {
  return render_diagnostics(envelope, diag::RenderOptions{.color = color});
}

// The column the subject starts at, which is the point of padding the
// verb at all. Read from the rendered line rather than from the layout
// code, so a change to either shows up here.
usize subject_column(const std::string& line) {
  return line.find_first_not_of(' ');
}

// Collects blocks instead of writing them, so a test can read which
// stream each half of a report reached.
struct Collector {
  std::string text;

  static void write(void* ctx, std::string_view block) {
    static_cast<Collector*>(ctx)->text += block;
  }
};

struct Streams {
  std::string out;
  std::string err;
};

Streams report_to(const Envelope& envelope,
                  bool json = false,
                  bool quiet = false) {
  Collector out;
  Collector err;
  report(Logger(&Collector::write, &out), Logger(&Collector::write, &err),
         envelope, term::ColorMode::Never, i18n::Language::EnUs, json, quiet);
  return Streams{.out = std::move(out.text), .err = std::move(err.text)};
}

}  // namespace

TEST_CASE("Result lines start their subject in one column") {
  const Envelope compiled = [] {
    Envelope envelope;
    envelope.command = "compile";
    envelope.status = Status::Ok;
    envelope.outcome = Outcome::Compiled;
    envelope.output_path = "main";
    envelope.output_bytes = 1;
    envelope.wall_ns = 1;
    return envelope;
  }();

  Envelope checked;
  checked.command = "check";
  checked.status = Status::Ok;
  checked.outcome = Outcome::Checked;
  checked.receipt_kind = ReceiptKind::Check;
  checked.file_count = 1;

  const std::string built_line = text(built("out/demo", 1, 1));
  const std::string compiled_line = text(compiled);
  const std::string checked_line = text(checked);

  CHECK(subject_column(built_line) == subject_column(compiled_line));
  CHECK(subject_column(built_line) == subject_column(checked_line));
  CHECK(built_line.starts_with("Summary"));
  CHECK(compiled_line.starts_with("Compiled"));
  CHECK(checked_line.starts_with("Summary"));
}

TEST_CASE("The JSON reports the SDK a native link resolved") {
  Envelope envelope = built("out/app", 1, 1);
  const std::string plain = render_json(envelope, i18n::Language::EnUs);
  CHECK(plain.find("\"link_sdk\":null") != std::string::npos);

  envelope.link_sdk_path = "/SDKs/MacOSX.sdk";
  const std::string linked = render_json(envelope, i18n::Language::EnUs);
  CHECK(linked.find("\"link_sdk\":\"/SDKs/MacOSX.sdk\"") != std::string::npos);
}

TEST_CASE("A build that read a manifest reports what it built") {
  Envelope package = built("out/proj/app", 1, 1);
  package.built_name = "proj";
  package.built_count = 2;

  CHECK(text(package).find("Summary   1 package built") == 0);
  CHECK(render_json(package, i18n::Language::EnUs)
            .find("\"subject\":\"1 package built\"") != std::string::npos);

  package.built_count = 1;
  CHECK(text(package).find("Summary   1 package built") == 0);

  Envelope suite = built("out/std", 0, 2000000);
  suite.built_name = "alcy/std";
  suite.built_count = 17;
  suite.built_suite = true;

  const std::string line = text(suite);
  CHECK(line.find("Summary   17 packages built") == 0);
  // A suite's output is a directory, so the note names the time and
  // the peak, never a byte count.
  CHECK(line.find("KiB") == std::string::npos);
  CHECK(line.find("bytes") == std::string::npos);
  CHECK(render_json(suite, i18n::Language::EnUs)
            .find("\"subject\":\"17 packages built\"") != std::string::npos);

  // A check names what it read, so the document carries a subject for
  // the machine reader and the old stats stay for the precise counts.
  Envelope checked;
  checked.command = "check";
  checked.status = Status::Ok;
  checked.outcome = Outcome::Checked;
  checked.receipt_kind = ReceiptKind::Check;
  checked.file_count = 1;
  CHECK(render_json(checked, i18n::Language::EnUs)
            .find("\"subject\":\"1 check passed\"") != std::string::npos);
}

TEST_CASE("Quiet drops the result line but keeps the diagnostics") {
  const Envelope envelope = built("out/quiet", 1, 1);
  const Streams loud = report_to(envelope, false, false);
  const Streams quiet = report_to(envelope, false, true);
  CHECK_FALSE(loud.out.empty());
  CHECK(quiet.out.empty());
}

TEST_CASE("A run reports no result line, having announced itself already") {
  // The announcement carries the name, and it is printed before the
  // program's own output. A second line afterwards would sit below that
  // output and read as more of it.
  Envelope ran;
  ran.command = "run";
  ran.status = Status::Ok;
  ran.outcome = Outcome::Ran;
  ran.output_path = "demo";
  ran.wall_ns = 30ull * 1000ull * 1000ull * 1000ull;

  CHECK(text(ran).empty());
  // The outcome still says what happened, for a machine: only the
  // human-facing line is gone.
  CHECK(render_json(ran, i18n::Language::EnUs).find("\"outcome\":\"ran\"") !=
        std::string::npos);
}

TEST_CASE("A test run reports its tests in the json result") {
  Envelope listing;
  listing.command = "test";
  listing.status = Status::Ok;
  listing.outcome = Outcome::Listed;
  listing.test_count = 2;
  listing.test_labels = {"main::adds", "util::parses"};

  const std::string listed = render_json(listing, i18n::Language::EnUs);
  CHECK(listed.find("\"tests\":2") != std::string::npos);
  CHECK(listed.find("\"test_labels\":[\"main::adds\",\"util::parses\"]") !=
        std::string::npos);

  // A run says how many tests it selected and how many failed; the
  // verdicts themselves are lines on standard error, so the document
  // carries no array of names.
  Envelope ran;
  ran.command = "test";
  ran.status = Status::Ok;
  ran.outcome = Outcome::Tested;
  ran.test_count = 2;
  ran.test_failed = 1;

  const std::string tested = render_json(ran, i18n::Language::EnUs);
  CHECK(tested.find("\"tests\":2") != std::string::npos);
  CHECK(tested.find("\"test_failures\":1") != std::string::npos);
  CHECK(tested.find("test_labels") == std::string::npos);
  CHECK(tested.find("\"test_ended_early\":false") != std::string::npos);

  // A run that died inside a test reports the tests it selected and none
  // of the failures it did not live to count, so the document says the run
  // stopped rather than leaving the missing verdicts to arithmetic.
  Envelope stopped;
  stopped.command = "test";
  stopped.test_count = 2;
  stopped.test_ended_early = true;

  const std::string early = render_json(stopped, i18n::Language::EnUs);
  CHECK(early.find("\"test_ended_early\":true") != std::string::npos);
}

TEST_CASE("A test summary is the one line a tail of the log shows") {
  Envelope passed;
  passed.command = "test";
  passed.test_ran = true;
  passed.status = Status::Ok;
  passed.outcome = Outcome::Tested;
  passed.receipt_kind = ReceiptKind::Test;
  passed.profile_name = "debug";
  passed.test_count = 305;
  passed.test_failed = 0;
  passed.wall_ns = 1'470'000'000ull;
  CHECK(text(passed) ==
        "Summary   305 tests passed  (debug profile, 1.47 s)\n");

  // A failing run has an Error status, but it still reached its tests:
  // the summary is a result rather than a diagnostic, and it is the
  // only line that says what happened.
  Envelope failed;
  failed.command = "test";
  failed.test_ran = true;
  failed.status = Status::Error;
  failed.outcome = Outcome::Failed;
  failed.receipt_kind = ReceiptKind::Test;
  failed.profile_name = "debug";
  failed.test_count = 305;
  failed.test_failed = 2;
  failed.failed_units = {"main::a", "main::b"};
  failed.wall_ns = 1'470'000'000ull;
  CHECK(text(failed) ==
        "Summary   2 of 305 tests failed: main::a, main::b  (debug "
        "profile, 1.47 s)\n");

  // A run that stopped inside a test cannot say how many passed, so it
  // names the stop instead of turning the missing verdicts into failures.
  Envelope stopped;
  stopped.command = "test";
  stopped.test_ran = true;
  stopped.status = Status::Error;
  stopped.outcome = Outcome::Failed;
  stopped.receipt_kind = ReceiptKind::Test;
  stopped.profile_name = "debug";
  stopped.test_count = 305;
  stopped.units_run = 2;
  stopped.test_failed = 1;
  stopped.failed_units = {"main::failing"};
  stopped.test_ended_early = true;
  stopped.wall_ns = 1'470'000'000ull;
  CHECK(text(stopped) ==
        "Summary   1 of 2 tests failed: main::failing  (debug profile, "
        "1.47 s, stopped early)\n");

  // An empty selection still ran: the summary says zero rather than
  // leaving the log without a verdict.
  Envelope empty;
  empty.command = "test";
  empty.test_ran = true;
  empty.status = Status::Ok;
  empty.outcome = Outcome::Tested;
  empty.receipt_kind = ReceiptKind::Test;
  empty.profile_name = "debug";
  empty.wall_ns = 1'470'000'000ull;
  CHECK(text(empty) == "Summary   0 tests passed  (debug profile, 1.47 s)\n");
}

TEST_CASE("A scaffold reports its own shape, not a padded column") {
  // `Created package` is longer than the column and says something
  // different from a build, so it is not padded to match.
  Envelope envelope;
  envelope.command = "new";
  envelope.status = Status::Ok;
  envelope.outcome = Outcome::CreatedPackage;
  envelope.package_name = "demo";
  envelope.package_dir = "demo";
  envelope.wall_ns = 1000;

  const std::string line = text(envelope);
  CHECK(line == "Created package demo in demo  (1.00 us)\n");
}

TEST_CASE("A member scaffold says which suite it joined") {
  Envelope envelope;
  envelope.command = "new";
  envelope.status = Status::Ok;
  envelope.outcome = Outcome::CreatedPackage;
  envelope.package_name = "cli";
  envelope.package_dir = "first-party/cli";
  envelope.suite_name = "acme/tools";
  envelope.wall_ns = 1000;

  const std::string line = text(envelope);
  CHECK(line ==
        "Created package cli in first-party/cli (added to suite "
        "acme/tools)  (1.00 us)\n");
}

TEST_CASE("A suite scaffold has its own verb") {
  Envelope envelope;
  envelope.command = "new";
  envelope.status = Status::Ok;
  envelope.outcome = Outcome::CreatedSuite;
  envelope.package_name = "tools";
  envelope.package_dir = "tools";
  envelope.wall_ns = 1000;

  const std::string line = text(envelope);
  CHECK(line == "Created suite tools in tools  (1.00 us)\n");
}

TEST_CASE("A check pluralizes its counts") {
  Envelope one;
  one.command = "check";
  one.status = Status::Ok;
  one.outcome = Outcome::Checked;
  one.receipt_kind = ReceiptKind::Check;
  one.profile_name = "debug";
  one.file_count = 1;
  one.module_count = 1;
  one.function_count = 1;

  Envelope two;
  two.command = "check";
  two.status = Status::Ok;
  two.outcome = Outcome::Checked;
  two.receipt_kind = ReceiptKind::Check;
  two.profile_name = "debug";
  two.file_count = 2;
  two.module_count = 3;
  two.function_count = 4;

  CHECK(text(one).starts_with(
      "Summary   1 check passed  [1 file, 1 module, 1 function] (debug "
      "profile,"));
  CHECK(text(two).starts_with(
      "Summary   1 check passed  [2 files, 3 modules, 4 functions] (debug "
      "profile,"));
}

TEST_CASE("A size is counted below a kibibyte and scaled above it") {
  // Whole microseconds make the expected strings readable; the scaling
  // is what is under test, not the precision.
  constexpr u64 US = 1000;
  // A build with no bytes wrote nothing, so the subject bracket is
  // left out entirely.
  CHECK(text(built("out/a", 0, US)).find("(debug profile, 1.00 us)") !=
        std::string::npos);
  CHECK(text(built("out/a", 0, US)).find('[') == std::string::npos);
  CHECK(text(built("out/a", 1, US)).find("[1 byte] (debug profile, 1.00 us)") !=
        std::string::npos);
  CHECK(text(built("out/a", 1023, US))
            .find("[1023 bytes] (debug profile, 1.00 us)") !=
        std::string::npos);
  CHECK(text(built("out/a", 1024, US))
            .find("[1.0 KiB] (debug profile, 1.00 us)") != std::string::npos);
  constexpr u64 MIB = static_cast<u64>(1024) * 1024;
  CHECK(text(built("out/a", MIB, US))
            .find("[1.0 MiB] (debug profile, 1.00 us)") != std::string::npos);
}

// The peak memory is an invocation measurement like the wall time, so it
// rides on the same note; a platform that cannot measure it leaves the
// field out of the text rather than printing a zero, and the JSON keeps
// the field so a consumer sees one shape everywhere.
TEST_CASE("A result notes the peak memory when the platform measured it") {
  Envelope measured = built("out/demo", 2048, 2000000);
  measured.peak_memory_bytes = 2 * static_cast<u64>(1024) * 1024;
  CHECK(text(measured).find("[2.0 KiB] (debug profile, 2.00 ms, 2.0 MiB "
                            "peak)") != std::string::npos);
  CHECK(render_json(measured, i18n::Language::EnUs)
            .find("\"peak_memory_bytes\":2097152") != std::string::npos);

  const Envelope unmeasured = built("out/demo", 2048, 2000000);
  CHECK(text(unmeasured).find("peak") == std::string::npos);
  CHECK(render_json(unmeasured, i18n::Language::EnUs)
            .find("\"peak_memory_bytes\":0") != std::string::npos);
}

// A failure the envelope carries is a diagnostic like any other: the
// marker is the renderer's, and the message is the only thing the
// producer supplied.
TEST_CASE("A failure with no bag is a diagnostic of its own") {
  Envelope envelope;
  envelope.command = "build";
  envelope.status = Status::Error;
  envelope.failure =
      diag::message(diag::Severity::Error, "--emit needs a value");

  CHECK(complaints(envelope) == "error: --emit needs a value\n");
  CHECK(text(envelope).empty());
  const std::string json = render_json(envelope, i18n::Language::EnUs);
  CHECK(json.find("\"status\":\"error\"") != std::string::npos);
  CHECK(json.find("\"summary\":\"--emit needs a value\"") != std::string::npos);
  // The document reports it where every other error is, so a reader has
  // one array rather than an array and a summary to reconcile.
  CHECK(json.find("\"severity\":\"error\"") != std::string::npos);
  CHECK(json.find("\"code\":null") != std::string::npos);
  CHECK(json.find("\"primary\":null") != std::string::npos);
}

TEST_CASE("A failure with a diagnostic prints no result line") {
  // The diagnostic is the report. A second line announcing a result
  // beside an error is a contradiction, and the absence of one is what
  // a reader greps for.
  Envelope envelope;
  envelope.command = "check";
  envelope.status = Status::Error;

  CHECK(text(envelope).empty());
  CHECK(render_json(envelope, i18n::Language::EnUs)
            .find("\"outcome\":\"failed\"") != std::string::npos);
}

// A report is written as one block, so it has to end in exactly one
// newline whatever it contains. A diagnostic contributes its own lines
// and adds nothing to them.
TEST_CASE("Every text report is one finished block") {
  CHECK(is_block(text(built("out/demo", 2048, 2000000))));

  Envelope failure;
  failure.command = "build";
  failure.status = Status::Error;
  failure.failure =
      diag::message(diag::Severity::Error, "--emit needs a value");
  CHECK(is_block(complaints(failure)));
  CHECK(text(failure).empty());

  mem::Arena arena;
  arena.reserve(1u << 20);
  diag::DiagBag bag{arena, i18n::Language::EnUs};
  bag.emit_untranslated(diag::Severity::Error, diag::Stage::Lexer, 1,
                        "first thing");
  bag.emit_untranslated(diag::Severity::Warning, diag::Stage::Lexer, 2,
                        "second thing");
  source::SourceManager sources;
  Envelope diagnosed;
  diagnosed.command = "check";
  diagnosed.status = Status::Error;
  diagnosed.bag = &bag;
  diagnosed.sources = &sources;
  const std::string two = complaints(diagnosed);
  CHECK(two == "error[EA001]: first thing\nwarning[WA002]: second thing\n");
  CHECK(is_block(two));
  // A success with warnings still reports the warnings, and still has a
  // result line of its own: the two go to different streams now, so
  // neither has to be missing for the other to make sense.
  diagnosed.status = Status::Ok;
  diagnosed.outcome = Outcome::Checked;
  CHECK(is_block(complaints(diagnosed)));
  CHECK(is_block(text(diagnosed)));
  CHECK(text(diagnosed) != two);
}

// A bag that ran out of room says so once, after what it did hold: the
// absent messages are the reason the run failed, and a reader looking
// for the first error needs to know they are not all that was found.
TEST_CASE("A bag that dropped diagnostics says how many") {
  mem::Arena arena;
  arena.reserve(mem::page_size());
  diag::DiagBag bag{arena, i18n::Language::EnUs};
  for (u32 i = 0; i < 1000; ++i) {
    bag.emit_untranslated(diag::Severity::Error, diag::Stage::Lexer, 1,
                          "full {}", i);
  }
  CHECK(bag.dropped_count() > 0);
  if (bag.dropped_count() == 0) {
    return;
  }
  source::SourceManager sources;
  Envelope envelope;
  envelope.command = "check";
  envelope.status = Status::Error;
  envelope.bag = &bag;
  envelope.sources = &sources;

  const std::string reported = complaints(envelope);
  CHECK(reported.find("diagnostics were dropped") != std::string::npos);
  CHECK(reported.find("ran out of memory") != std::string::npos);
  // The note is a note, not an error for a reader to trip over twice.
  CHECK(reported.find("note:") != std::string::npos);
  const std::string json = render_json(envelope, i18n::Language::EnUs);
  CHECK(json.find("\"severity\":\"note\"") != std::string::npos);
  CHECK(json.find("diagnostics were dropped") != std::string::npos);
}

// A reader who asked for the result does not want the complaints in the
// same stream. `alcy check > report.txt` keeps a clean file; `alcy run |
// grep` never sees them. `--json` is the exception, because a document a
// tool parses has to be whole, and it says so by carrying the
// diagnostics as fields.
TEST_CASE("A report splits the diagnostics from the result") {
  mem::Arena arena;
  arena.reserve(1u << 20);
  diag::DiagBag bag{arena, i18n::Language::EnUs};
  bag.emit_untranslated(diag::Severity::Warning, diag::Stage::Lexer, 2,
                        "unused value");
  source::SourceManager sources;
  Envelope envelope = built("out/demo", 2048, 2000000);
  envelope.bag = &bag;
  envelope.sources = &sources;

  const Streams text = report_to(envelope);
  CHECK(text.out.find("Summary   out/demo") == 0);
  CHECK(text.out.find("W2") == std::string::npos);
  CHECK(text.err == "warning[WA002]: unused value\n");
  CHECK(is_block(text.out));
  CHECK(is_block(text.err));

  const Streams json = report_to(envelope, true);
  CHECK(json.err.empty());
  CHECK(json.out.front() == '{');
  CHECK(json.out.find("\"summary\"") != std::string::npos);
  CHECK(json.out.find("\"component\":\"lexer\",\"id\":2") != std::string::npos);
  CHECK(is_block(json.out));
}

TEST_CASE("A failure reaches only one stream, and it is the error one") {
  Envelope envelope;
  envelope.command = "new";
  envelope.status = Status::Error;
  envelope.failure =
      diag::message(diag::Severity::Error, "`--json` only means anything here");

  const Streams text = report_to(envelope);
  CHECK(text.out.empty());
  CHECK(text.err == "error: --json only means anything here\n");

  // The same failure, asked for as a document: one document, carrying the
  // error, on the stream the tool is reading.
  const Streams json = report_to(envelope, true);
  CHECK(json.err.empty());
  CHECK(json.out.find("\"status\":\"error\"") != std::string::npos);
  CHECK(json.out.find("\"code\":null") != std::string::npos);
  // The markup is consumed for the terminal only; the JSON keeps the
  // catalog text verbatim.
  CHECK(json.out.find("`--json`") != std::string::npos);
}

TEST_CASE("A silent success writes nothing to the error stream") {
  const Streams text = report_to(built("out/demo", 2048, 2000000));
  CHECK(text.err.empty());
  CHECK(text.out.find("Summary") == 0);
}

TEST_CASE(
    "A bag past the print limit says how many diagnostics were not shown") {
  mem::Arena arena;
  arena.reserve(8u << 20);
  diag::DiagBag bag{arena, i18n::Language::EnUs};
  for (u32 i = 0; i < 105; ++i) {
    bag.emit_untranslated(diag::Severity::Error, diag::Stage::Lexer, 1,
                          "problem {}", i);
  }
  source::SourceManager sources;
  Envelope envelope;
  envelope.command = "check";
  envelope.status = Status::Error;
  envelope.bag = &bag;
  envelope.sources = &sources;

  const std::string reported = complaints(envelope);
  // Exactly the cap is printed, and the tail says what was left out.
  CHECK(reported.find("the first 100 diagnostics are shown") !=
        std::string::npos);
  CHECK(reported.find("problem 99") != std::string::npos);
  CHECK(reported.find("problem 100") == std::string::npos);
  CHECK(reported.find("problem 104") == std::string::npos);
}

TEST_CASE("The check summary counts warnings across configurations") {
  mem::Arena arena;
  arena.reserve(1u << 20);
  diag::DiagBag first{arena, i18n::Language::EnUs};
  first.emit_untranslated(diag::Severity::Warning, diag::Stage::Lexer, 3,
                          "first warning");
  diag::DiagBag second{arena, i18n::Language::EnUs};
  second.emit_untranslated(diag::Severity::Warning, diag::Stage::Lexer, 4,
                           "second warning");
  second.emit_untranslated(diag::Severity::Warning, diag::Stage::Lexer, 5,
                           "third warning");
  source::SourceManager sources;
  Envelope envelope;
  envelope.command = "check";
  envelope.status = Status::Ok;
  envelope.outcome = Outcome::Checked;
  envelope.receipt_kind = ReceiptKind::Check;
  envelope.file_count = 2;
  ConfigReport one;
  one.target = "x86_64-unknown-linux-gnu";
  one.status = Status::Ok;
  one.bag = &first;
  one.sources = &sources;
  ConfigReport two;
  two.target = "aarch64-unknown-linux-gnu";
  two.status = Status::Ok;
  two.bag = &second;
  two.sources = &sources;
  envelope.configs = {one, two};

  const std::string line = text(envelope);
  CHECK(line.find("3 warnings") != std::string::npos);

  // No findings, no annotation: a quiet check stays quiet.
  Envelope clean;
  clean.command = "check";
  clean.status = Status::Ok;
  clean.outcome = Outcome::Checked;
  clean.receipt_kind = ReceiptKind::Check;
  clean.file_count = 2;
  one.bag = nullptr;
  two.bag = nullptr;
  clean.configs = {one, two};
  CHECK(text(clean).find("warning") == std::string::npos);
}

TEST_CASE("Colour reaches the verb, the subject, and nothing else") {
  const std::string plain = text(built("out/demo", 2048, 2000000), false);
  const std::string colored = text(built("out/demo", 2048, 2000000), true);

  CHECK(plain.find("\x1b[") == std::string::npos);
  CHECK(colored ==
        "\x1b[1m\x1b[92mSummary\x1b[0m   "
        "\x1b[4mout/demo\x1b[0m  "
        "\x1b[2m[2.0 KiB] (debug profile, 2.00 ms)\x1b[0m\n");
  // The JSON carries the sentence, not the layout: a consumer wants the
  // text, and a line of escape codes is not text.
  const std::string json =
      render_json(built("out/demo", 2048, 2000000), i18n::Language::EnUs);
  CHECK(json.find("\"summary\":\"Summary   out/demo  [2.0 KiB] (debug "
                  "profile, 2.00 ms)\"") != std::string::npos);
  CHECK(json.find("\"outcome\":\"built\"") != std::string::npos);
  CHECK(json.find("\x1b[") == std::string::npos);
}

}  // namespace cli
