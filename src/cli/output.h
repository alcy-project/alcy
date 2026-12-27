// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "cli/logger.h"
#include "cli/trace.h"
#include "diag/diagnostic.h"
#include "diag/render.h"
#include "fpag/base/numeric.h"
#include "fpag/term/color_mode.h"
#include "i18n/language.h"
#include "pipeline/cache.h"

namespace pipeline {
struct ManifestProbe;
struct PipelineContext;
}  // namespace pipeline

namespace diag {

class DiagBag;

}  // namespace diag

namespace source {

class SourceManager;

}  // namespace source

namespace cli {

// What a command did, as a word rather than a sentence. The renderer owns
// the wording so that it lives in one place, and a tool reading the JSON
// gets a stable name instead of an English string it has to parse.
enum class Outcome : u8 {
  Failed,
  Built,
  Compiled,
  Checked,
  Linted,
  Ran,
  // Tests ran: the package was built with its tests and each selected one
  // executed.
  Tested,
  // The tests were named and not run: `--list` answers what a run
  // would select.
  Listed,
  CreatedPackage,
  CreatedProject,
  Formatted,
  // The build output a clean removed, or would remove under --dry-run.
  Cleaned,
  // The command wrote its result to standard output. Nothing else may
  // follow it there, so it reports no result line of its own.
  Piped,
};

// Whether the command did what it was asked to do. A command sets it
// once, at its success exit; the default is failure, so a path that
// returns early reports an error it already put in the bag.
enum class Status : u8 {
  Ok,
  Error,
};

// Which command's closing receipt an envelope carries. The command
// sets it once a unit has run; `None` until then, and forever for a
// command that reports no receipt. The renderer phrases by this
// rather than by the command's name, so a missing kind is a compile
// error at the switch, not a silently different line.
enum class ReceiptKind : u8 {
  None,
  Check,
  Build,
  Test,
  Fmt,
  Lint,
};

// One directory a clean removed (or would remove), with the bytes it
// held. The path is spelled the way the report names it.
struct CleanedPath {
  std::string path;
  u64 bytes = 0;
};

// One target the command checked or built, with the diagnostics its run
// produced. Owned by the envelope that produced it; the bag and the
// sources are kept alive by the per-configuration contexts the caller
// stores in `owned_contexts`.
struct ConfigReport {
  // The triple that was checked or built, as given on the command line
  // (or taken from the manifest for `--all-targets`).
  std::string target;
  Status status = Status::Error;
  usize file_count = 0;
  usize module_count = 0;
  usize function_count = 0;
  // Wall time of this configuration alone, for its unit line.
  u64 duration_ns = 0;
  // What the configuration wrote (`build`): the first artifact's path
  // and its size. Empty and zero for a configuration that reported
  // neither, and for every `check`.
  std::string output_path;
  u64 output_bytes = 0;
  // What the build cache did for this configuration (`build`); `check`
  // never consults it.
  pipeline::CacheOutcome cache = pipeline::CacheOutcome::Off;
  const diag::DiagBag* bag = nullptr;
  const source::SourceManager* sources = nullptr;
};

// What one command did. Filled in as the command runs and rendered once,
// at the end, by whichever renderer the invocation asked for.
struct Envelope {
  // The verb, as spelled on the command line.
  std::optional<std::string_view> command;
  Status status = Status::Error;
  // What the command did, or `Failed` if it did not. The default is
  // failure, so a path that returns early without saying what it reached
  // says it reached nothing.
  Outcome outcome = Outcome::Failed;
  // Presentation context resolved by the CLI rather than by the renderer.
  std::string path_base;
  diag::ConfigurationView configuration;
  // Why a command failed, for a failure raised before any context existed
  // to hold a bag: a rejected flag combination is the only kind left. It
  // is a diagnostic all the same, so it renders through the marker every
  // other error uses, and it carries no code because no check area
  // allocated one for a command line.
  //
  // The message is a view of text the producer keeps alive for the
  // report, on the same terms as the bag below. Absent for a failure the
  // bag already explains, and for every success.
  std::optional<diag::Diagnostic> failure;
  // What the command wrote, as the caller would name it. Empty when it
  // wrote nothing, which is what a check does.
  std::string output_path;
  // The host SDK or import library a native executable link resolved.
  // Empty for an artifact that never linked and for a link another
  // driver performed. This is the one host input the JSON reports.
  std::string link_sdk_path;
  // What a scaffold created, and where. Only set by `new` and `init`.
  std::string package_name;
  std::string package_dir;
  // What the build cache did: off when it was not consulted, miss when
  // the frontend ran, hit when the frontend was skipped. Only `build`
  // consults it; every other command leaves the default.
  pipeline::CacheOutcome cache = pipeline::CacheOutcome::Off;
  // The project a scaffold joined or made, spelled `owner/name` or
  // `name`. Empty for everything else.
  std::string project_name;
  // What the scaffold did about an existing .gitignore, for the receipt
  // note: appended the output entry to it, or found it already there.
  bool gitignore_appended = false;
  bool gitignore_already_ignored = false;
  // How many of the `.alcy/` files `--full` writes already existed and
  // were kept. Zero when nothing was kept.
  u32 kept_config_files = 0;
  // What a build built: the name of the package or project named in its
  // manifest, and how many targets or member packages went into it.
  // The name is the manifest's package name for a package build, and
  // the project's `owner/name` (or `name` when owner-less) for a project
  // build. Empty for every command that is not one of those builds.
  std::string built_name;
  // Whether a build built a project rather than a single package.
  bool built_project = false;
  // The targets a package build produced, or the member packages a
  // project build built. Zero outside those builds.
  usize built_count = 0;
  // Counts worth reporting. Zero means the command has no such
  // measurement, which is why they are not optional: a package with no
  // files and a package that was not counted read the same, and only one
  // of them is a bug worth reporting.
  usize file_count = 0;
  usize module_count = 0;
  usize function_count = 0;
  // Findings a lint run reported. Zero for every other verb, which has
  // no findings to count.
  usize lint_count = 0;
  // Repairs a lint run wrote. Zero when --fix was not given or nothing
  // needed one.
  usize fix_count = 0;
  // Tests a test run selected, and how many of them failed. Zero for every
  // other verb, and zero for a run that stopped before the first test.
  // Whether the tests were actually run, as opposed to listed, built
  // without running, or rejected before any test was reached. An empty
  // selection still ran and still reports a summary of zero tests.
  bool test_ran = false;
  usize test_count = 0;
  usize test_failed = 0;
  // Whether a run in one process stopped inside a test. The counts above
  // then describe the selection rather than what finished: the process is
  // the only witness to the tests it carried, it is gone, and the ones
  // after the death carry no verdict, so the passes cannot be read as the
  // whole selection.
  bool test_ended_early = false;
  // The tests a listing named, in report order. Empty for a run, which
  // reports the count instead, and for every other verb.
  std::vector<std::string> test_labels;
  // Size of what the command wrote, or zero when it wrote nothing to
  // measure: the artifact's size for a build or a compile, and the bytes a
  // test run captured from its tests when the run's own output was a
  // document. The two never meet, because a command is one
  // verb; a test run's text report captures nothing and reports zero.
  u64 output_bytes = 0;
  // Wall time of the whole invocation, measured by the caller with a
  // monotonic clock. The profiler's clock is wall-clock derived and is
  // not used for it.
  u64 wall_ns = 0;
  // Peak resident set size of this process in bytes, measured once at
  // the end of the invocation. Zero when the platform offers no way to
  // measure it, which the text note reads as absence; the JSON document
  // always carries the field, so a consumer reads the same shape on
  // every platform.
  u64 peak_memory_bytes = 0;
  // Diagnostics in emission order, borrowed from the invocation's
  // context. Both are null until a command has one, which is also the
  // case for a failure raised before any context exists.
  const diag::DiagBag* bag = nullptr;
  const source::SourceManager* sources = nullptr;
  // Recorded phases, empty unless --timings or --time-trace ran. Copied
  // rather than borrowed because the profiler's storage is not the
  // envelope's to keep alive, and carried with the profiler that resolves
  // their names.
  TraceCapture trace;
  // Whether the result prints the phase summary (--timings), and whether
  // that summary keeps every phase (--timings=full).
  bool timings = false;
  bool timings_full = false;
  // The per-target reports for a multi-configuration invocation
  // (`--all-targets`, or repeated `--target`). Empty for a single
  // configuration, which renders exactly as it did before this field
  // existed. The contexts that produced them stay alive here too, so
  // the bags and sources the reports point at outlive the render.
  std::vector<ConfigReport> configs;
  // What a clean removed, or would remove under `--dry-run`: one entry
  // per directory, with the bytes it held. Empty for a clean that
  // found nothing.
  std::vector<CleanedPath> clean_paths;
  // Whether the clean was a dry run: the paths are what a real run
  // would remove, and nothing was written.
  bool clean_dry_run = false;
  std::vector<std::unique_ptr<pipeline::PipelineContext>> owned_contexts;
  // The closing receipt: a `Summary` line saying what ran and how it
  // ended, printed whenever at least one unit ran. The counts and
  // names below say how many ran and which of them failed, in run
  // order.
  ReceiptKind receipt_kind = ReceiptKind::None;
  usize units_run = 0;
  std::vector<std::string> failed_units;
  // The profile the receipt's note names (`debug profile`), and whether
  // the run linked freestanding. Empty and false keep both out of the
  // note, which is what `fmt` and `lint` do.
  std::string profile_name;
  bool freestanding = false;
  // The text report's diagnostics already reached standard error as
  // each unit finished, so the report writes only the receipt.
  bool diagnostics_streamed = false;
};

// The diagnostics, as one block: everything in the bag, then a failure
// the envelope carries itself. Empty when there is nothing to report,
// which is what a command that succeeded quietly has.
//
// Standard error, because a reader who asked for the result does not want
// the complaints in the same stream: `alcy check > report.txt` keeps a
// clean file, and `alcy run | grep` never sees them at all.
std::string render_diagnostics(const Envelope& envelope,
                               const diag::RenderOptions& r);

// The diagnostics of one bag, as one block, for a caller that renders
// configurations separately from the aggregate report.
std::string render_bag_diagnostics(const diag::DiagBag& bag,
                                   const source::SourceManager& sources,
                                   const diag::RenderOptions& options);

// The result line and the timings summary, as one block. Empty for a
// failure the diagnostics already explain, and for a run, which announced
// itself before the program started. `quiet` drops the result line but
// keeps the timings a caller explicitly asked for.
std::string render_result(const Envelope& envelope,
                          const diag::RenderOptions& r,
                          bool quiet = false);

// One result line, without the time trace, for a caller that needs it
// on the other stream. `run` writes its build's result to standard
// error before the program starts, since standard output belongs to the
// program.
std::string render_result_line(const Envelope& envelope,
                               const diag::RenderOptions& r);

// Shared styling helpers the renderers use; the definitions state what
// each one does.
void append_bold_bright_green(std::string& out, std::string_view text);
void append_underline(std::string& out, std::string_view text);
void append_dim(std::string& out, std::string_view text);
void append_red(std::string& out, std::string_view text);

// A verb and its subject, in the column every result line uses. The
// verb's colour is the run's verdict: a failing line opens red, a
// passing one green.
void render_labelled(std::string& out,
                     std::string_view verb,
                     std::string_view subject,
                     bool pad_verb,
                     bool color,
                     bool newline,
                     bool success = true);

// Writes the line that labels what a command is about to do, to
// `err`, immediately before the command does it.
//
// Standard error because standard output belongs to whatever the
// command is about to run: `alcy run | grep` sees the program's output
// and nothing else. The options carry the capability of the stream
// actually written to, so a label on a redirected standard error is
// plain while one on a terminal is not.
void announce(const Logger& err,
              std::string_view verb,
              std::string_view subject,
              const diag::RenderOptions& options);

// One finished unit -- a checked or built configuration -- as a dim line
// on standard error, with `FAILED` in red appended when it failed, so a
// failure is findable even where it produced no diagnostic.
void report_unit(const Logger& err,
                 std::string_view name,
                 u64 duration_ns,
                 bool failed,
                 const diag::RenderOptions& options);

// What a manifest calls itself, for an announce line: the package or
// project name, spelled as the announce spells it (`package demo`,
// `project owner/name`), with a project's member spellings beside it.
// Nothing when the manifest does not parse: the command's own run
// reports that, and a second telling from here would only repeat it.
struct ManifestSubject {
  std::string name;
  std::string display;
  bool project = false;
  std::vector<std::string> members;
};

std::optional<ManifestSubject> manifest_subject(
    pipeline::PipelineContext& ctx,
    const pipeline::ManifestProbe& found,
    i18n::Language language);

// Records what was written and how large it is. The pipeline resolved the
// path, so the report names the file that exists and measures that, rather
// than leaving the reader to guess which of the requested and the written
// differ. Any command that produces an artifact records it this way.
void record_output(const std::string& output, Envelope& envelope);

// One JSON document: the result and its diagnostics. Trace events are
// not embedded; `--time-trace` writes them to a file through
// render_trace_json.
std::string render_json(const Envelope& envelope, i18n::Language language);

// One Chrome Trace Event Format document carrying every recorded phase
// and resident-set counter, for --time-trace=<path>. It is written to
// the named file rather than embedded in the result envelope.
std::string render_trace_json(const Envelope& envelope);

// Writes a finished envelope: the diagnostics to `err` and the result to
// `out`, as text, or the whole thing to `out` as one JSON document when
// the invocation asked for it. This is the only exit for command results,
// which is what keeps "standard output is exactly one JSON document" true
// without any command knowing that JSON exists.
//
// The colour mode is a mode rather than a decision, because this is where
// the decision is made: each half is styled by the stream it lands on, so
// redirecting one of them does not decide whether the other is readable.
// `quiet` suppresses the human result line; diagnostics and an explicitly
// requested trace still print.
void report(const Logger& out,
            const Logger& err,
            const Envelope& envelope,
            term::ColorMode color_mode,
            i18n::Language language,
            bool json,
            bool quiet);

// Elapsed time since start, in nanoseconds, on a monotonic clock. One
// call per phase boundary is the whole measurement.
u64 elapsed_ns_since(std::chrono::steady_clock::time_point start);

}  // namespace cli
