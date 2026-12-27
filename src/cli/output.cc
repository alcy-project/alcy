// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "cli/output.h"

#include <algorithm>
#include <chrono>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cli/duration.h"
#include "cli/logger.h"
#include "cli/trace.h"
#include "cli/trace_report.h"
#include "debug/dcheck.h"
#include "diag/bag.h"
#include "diag/diagnostic.h"
#include "diag/json.h"
#include "diag/render.h"
#include "fmt/core.h"
#include "fmt/format.h"
#include "fpag/base/numeric.h"
#include "fpag/debug/profiler/profile_event.h"
#include "fpag/debug/profiler/profiler.h"
#include "fpag/io/io_util.h"
#include "fpag/mem/arena.h"
#include "fpag/str/string_pool_id.h"
#include "fpag/term/color_mode.h"
#include "fpag/term/color_style.h"
#include "fpag/term/console.h"
#include "fpag/term/style.h"
#include "i18n/language.h"
#include "i18n/messages.h"
#include "pipeline/artifact.h"
#include "pipeline/cache.h"
#include "pipeline/pipeline_context.h"
#include "pkg/manifest.h"
#include "source/source.h"
#include "text/json.h"

namespace cli {

using text::append_json_number;
using text::append_json_string;

namespace {

void append_diagnostic_text(std::string& out,
                            const diag::Diagnostic& diagnostic,
                            const source::SourceManager& sources,
                            diag::LineIndex& lines,
                            const diag::RenderOptions& options) {
  fmt::memory_buffer rendered;
  diag::render(diagnostic, rendered, options, diag::fetch_source, &sources,
               &lines);
  out.append(rendered.data(), rendered.size());
}

// A message with no span: the marker and the sentence are the whole of
// it, and the source manager has nothing to add. A span here would mean
// the source was not borrowed where the report renders, which is the
// producer's bug rather than something to paper over.
void append_diagnostic_text(std::string& out,
                            const diag::Diagnostic& diagnostic,
                            const diag::RenderOptions& options) {
  DCHECK(!diagnostic.has_primary);
  out += diag::render(diagnostic, options);
}

// An id the profiler never interned points outside its pool, so it is
// answered here. Empty is what an event without a name reports.
std::string_view resolve_name(const debug::Profiler& profiler,
                              str::StringPoolId id) {
  return id == str::INVALID_STRING_POOL_ID ? std::string_view()
                                           : profiler.name(id);
}

void append_trace_text(std::string& out, const Envelope& envelope, bool color) {
  if (!envelope.timings || envelope.trace.events.empty() ||
      envelope.trace.profiler == nullptr) {
    return;
  }
  // Every share answers against the invocation's wall - the number the
  // result line prints just above the trace - so the percentages in the
  // two blocks agree instead of referring to two nearly equal totals.
  const TraceReport report = build_trace_report(envelope.trace);
  out += '\n';
  out += render_trace_text(report, *envelope.trace.profiler, envelope.wall_ns,
                           color, envelope.timings_full);
}

void append_trace_events_json(std::string& out, const Envelope& envelope) {
  bool first = true;

  // Trace viewers read metadata events to name their tracks. Without
  // them a viewer falls back to the raw pid and tid, which says nothing
  // about which thread ran the build's split emission.
  const auto metadata = [&](std::string_view name, u32 pid, u64 tid,
                            std::string_view value) {
    if (!first) {
      out += ',';
    }
    first = false;
    out += R"({"name":)";
    append_json_string(out, name);
    out += R"(,"ph":"M","pid":)";
    append_json_number(out, pid);
    if (tid != 0) {
      out += R"(,"tid":)";
      append_json_number(out, tid);
    }
    out += R"(,"args":{"name":)";
    append_json_string(out, value);
    out += "}}";
  };

  const std::vector<debug::ProfileEvent>& events = envelope.trace.events;
  const u32 pid = events.empty() ? 0 : events.front().process_id;
  metadata("process_name", pid, 0, envelope.command.value_or("alcy"));
  // The first thread is the one that drove the command; the rest are the
  // emission workers. Each id appears once even though it recorded many
  // events.
  std::vector<u64> tids;
  u64 main_tid = 0;
  u64 main_start = 0;
  for (const debug::ProfileEvent& event : events) {
    if (main_tid == 0 || event.start_time_ns < main_start) {
      main_tid = event.thread_id;
      main_start = event.start_time_ns;
    }
    if (std::find(tids.begin(), tids.end(), event.thread_id) == tids.end()) {
      tids.push_back(event.thread_id);
    }
  }
  // The first span begins before the workers are spawned, so its thread
  // is the command's own even when a worker finishes first and is recorded
  // earlier in the event list.
  usize worker = 0;
  for (const u64 tid : tids) {
    if (tid == main_tid) {
      metadata("thread_name", pid, tid, "main");
    } else {
      ++worker;
      metadata("thread_name", pid, tid, "worker " + std::to_string(worker));
    }
  }

  const debug::Profiler& profiler = *envelope.trace.profiler;
  for (const auto& event : events) {
    if (!first) {
      out += ',';
    }
    first = false;
    out += R"({"name":)";
    append_json_string(out, resolve_name(profiler, event.name));
    out += R"(,"cat":)";
    append_json_string(out, resolve_name(profiler, event.category));
    out += R"(,"ph":"X","pid":)";
    append_json_number(out, event.process_id);
    out += R"(,"tid":)";
    append_json_number(out, event.thread_id);
    // Microseconds, which is the unit the trace viewers assume for a
    // complete event, and the call site that recorded it.
    out += R"(,"ts":)";
    append_json_number(out, static_cast<f64>(event.start_time_ns) / 1000.0);
    out += R"(,"dur":)";
    append_json_number(out, static_cast<f64>(event.duration_ns) / 1000.0);
    // The call site that recorded the phase, which is what turns a flat
    // list of names into something to navigate.
    out += R"(,"args":{)";
    out += R"("file":)";
    append_json_string(
        out, event.location.file != nullptr ? event.location.file : "");
    out += R"(,"line":)";
    append_json_number(out, event.location.line);
    out += '}';
    out += '}';
  }
  // The resident set sampled on a cadence while the command ran, as
  // counter events the trace viewers draw over the phases. The value is
  // bytes, the unit the envelope's peak already speaks.
  for (const MemorySample& sample : envelope.trace.memory_samples) {
    if (!first) {
      out += ',';
    }
    first = false;
    out += R"({"name":"vm_rss","ph":"C","pid":)";
    append_json_number(out, pid);
    out += R"(,"tid":)";
    append_json_number(out, main_tid);
    out += R"(,"ts":)";
    append_json_number(out, static_cast<f64>(sample.time_ns) / 1000.0);
    out += R"(,"args":{"rss":)";
    append_json_number(out, static_cast<f64>(sample.bytes) / 1024.0);
    out += "}}";
  }
}

// Whether the envelope carries a test run's own verdict. A test that
// fails reports a status of Error, but it still reached its tests; its
// summary is the one result line for the run, not a failure diagnostic.
bool has_test_summary(const Envelope& envelope) {
  return envelope.test_ran && (envelope.outcome == Outcome::Tested ||
                               envelope.outcome == Outcome::Failed);
}

// Whether the run the receipt summarizes held: a receipt that recorded
// failures reads its verb in the failure's colour, and names its verb
// by the outcome. `Summary` said only that the line was a digest; the
// verdict is what a reader of the last line is scanning for, in colour
// and in the word itself.
bool receipt_held(const Envelope& envelope) {
  return envelope.status != Status::Error;
}

// The verb each outcome reports itself as. Owned here so the wording
// lives in one place and a new outcome cannot add a second phrasing of
// the same result.
std::string_view verb_for(const Envelope& envelope, i18n::Language language) {
  using i18n::Key;
  if (envelope.receipt_kind != ReceiptKind::None ||
      has_test_summary(envelope)) {
    if (!receipt_held(envelope)) {
      return i18n::text<Key::CliVerbFailed>(language);
    }
    switch (envelope.receipt_kind) {
      case ReceiptKind::Check: return i18n::text<Key::CliVerbChecked>(language);
      case ReceiptKind::Build: return i18n::text<Key::CliVerbBuilt>(language);
      case ReceiptKind::Lint: return i18n::text<Key::CliVerbLinted>(language);
      case ReceiptKind::Fmt: return i18n::text<Key::CliVerbFormatted>(language);
      case ReceiptKind::Test: return i18n::text<Key::CliVerbPassed>(language);
      case ReceiptKind::None: break;
    }
  }
  switch (envelope.outcome) {
    case Outcome::Failed: return i18n::text<Key::CliVerbFailed>(language);
    case Outcome::Built: return i18n::text<Key::CliVerbBuilt>(language);
    case Outcome::Compiled: return i18n::text<Key::CliVerbCompiled>(language);
    case Outcome::Checked: return i18n::text<Key::CliVerbChecked>(language);
    case Outcome::Linted: return i18n::text<Key::CliVerbLinted>(language);
    case Outcome::Ran: return i18n::text<Key::CliVerbRan>(language);
    case Outcome::Tested: return i18n::text<Key::CliVerbTested>(language);
    case Outcome::Listed: return i18n::text<Key::CliVerbListed>(language);
    case Outcome::CreatedPackage:
      return i18n::text<Key::CliVerbCreatedPackage>(language);
    case Outcome::CreatedProject:
      return i18n::text<Key::CliVerbCreatedProject>(language);
    case Outcome::Formatted:
    case Outcome::Piped: return i18n::text<Key::CliVerbFormatted>(language);
    case Outcome::Cleaned: return i18n::text<Key::CliVerbCleaned>(language);
  }
  return i18n::text<Key::CliVerbFailed>(language);
}

// The JSON spells the same outcome as a name a tool can match on, so a
// consumer never has to read an English sentence to know what ran.
const char* outcome_name(Outcome outcome) {
  switch (outcome) {
    case Outcome::Failed: return "failed";
    case Outcome::Built: return "built";
    case Outcome::Compiled: return "compiled";
    case Outcome::Checked: return "checked";
    case Outcome::Linted: return "linted";
    case Outcome::Ran: return "ran";
    case Outcome::Tested: return "tested";
    case Outcome::Listed: return "listed";
    case Outcome::CreatedPackage: return "created-package";
    case Outcome::CreatedProject: return "created-project";
    case Outcome::Formatted: return "formatted";
    case Outcome::Cleaned: return "cleaned";
    case Outcome::Piped: return "piped";
  }
  return "failed";
}

// Where the subject of a result line starts, so the lines of a session
// read as a column. The longest verb is `Compiled`; the scaffold's
// `Created package` is longer still, and is the one result that is not
// a build of something, so it takes the column with it and lines up on
// the words after it.
constexpr usize VERB_COLUMN = 10;

// A count with its noun, pluralized. `1 file(s)` was neither: it reads
// as a placeholder in a sentence and as a mistake in a list. A language
// that carries the count inside its noun gets two messages and picks
// between them, which is why both arrive already composed.
// A subject's nouns are comma-joined, and the last one carries no
// separator after it.
void strip_trailing_separator(std::string& subject) {
  constexpr std::string_view SEPARATOR = ", ";
  if (subject.ends_with(SEPARATOR)) {
    subject.erase(subject.size() - SEPARATOR.size());
  }
}

void append_count(std::string& out,
                  usize count,
                  std::string_view one,
                  std::string_view many) {
  fmt::format_to(std::back_inserter(out), "{} {}", count,
                 count == 1 ? one : many);
}

// A size in the largest unit that leaves something in front of the
// point, so `742 bytes` and `16.4 KiB` and never `0.0 MiB`. Exact bytes
// below a kibibyte, which is the only figure worth counting there.
void append_size(std::string& out, u64 bytes, i18n::Language language) {
  constexpr f64 KIB = 1024.0;
  constexpr f64 MIB = KIB * KIB;
  constexpr f64 GIB = MIB * KIB;
  const f64 size = static_cast<f64>(bytes);
  if (size < KIB) {
    fmt::format_to(std::back_inserter(out), "{} {}", bytes,
                   bytes == 1 ? i18n::text<i18n::Key::CliByteSingular>(language)
                              : i18n::text<i18n::Key::CliBytePlural>(language));
  } else if (size < MIB) {
    fmt::format_to(std::back_inserter(out), "{:.1f} KiB", size / KIB);
  } else if (size < GIB) {
    fmt::format_to(std::back_inserter(out), "{:.1f} MiB", size / MIB);
  } else {
    fmt::format_to(std::back_inserter(out), "{:.1f} GiB", size / GIB);
  }
}

std::string_view noun_for(usize count,
                          std::string_view one,
                          std::string_view many) {
  return count == 1 ? one : many;
}

std::string join_names(const std::vector<std::string>& names) {
  std::string joined;
  for (const std::string& name : names) {
    if (!joined.empty()) {
      joined += ", ";
    }
    joined += name;
  }
  return joined;
}

// The file, module and function counts a check read, as its subject
// once spelled them and as its receipt note still does.
std::string check_counts(const Envelope& envelope, i18n::Language language) {
  using i18n::Key;
  std::string subject;
  if (envelope.file_count > 0) {
    append_count(subject, envelope.file_count,
                 i18n::text<Key::CliFileSingular>(language),
                 i18n::text<Key::CliFilePlural>(language));
    subject += ", ";
  }
  if (envelope.module_count > 0) {
    append_count(subject, envelope.module_count,
                 i18n::text<Key::CliModuleSingular>(language),
                 i18n::text<Key::CliModulePlural>(language));
    subject += ", ";
  }
  if (envelope.function_count > 0) {
    append_count(subject, envelope.function_count,
                 i18n::text<Key::CliFunctionSingular>(language),
                 i18n::text<Key::CliFunctionPlural>(language));
  }
  strip_trailing_separator(subject);
  return subject;
}

// The names of the units that failed, comma-joined: the subject's
// facts name them, so a reader of the last line can go at each one
// with the log it wants.
std::string failed_unit_names(const Envelope& envelope) {
  if (!envelope.configs.empty()) {
    std::string names;
    for (const ConfigReport& config : envelope.configs) {
      if (config.status == Status::Ok) {
        continue;
      }
      if (!names.empty()) {
        names += ", ";
      }
      names += config.target;
    }
    return names;
  }
  return join_names(envelope.failed_units);
}

// The receipt's phrase: what ran. A failure states its share of the
// units that ran - a run stopped partway cannot read as a share of a
// whole it never reached - and the names ride the note's subject
// bracket, where the other facts about the units live.
std::string receipt_subject(const Envelope& envelope, i18n::Language language) {
  using i18n::Key;
  ReceiptKind kind = envelope.receipt_kind;
  // An envelope that recorded a test run without setting a kind
  // still phrases as a test receipt.
  if (kind == ReceiptKind::None && envelope.test_ran) {
    kind = ReceiptKind::Test;
  }
  switch (kind) {
    case ReceiptKind::Check: {
      if (!envelope.configs.empty()) {
        usize failed = 0;
        for (const ConfigReport& config : envelope.configs) {
          if (config.status != Status::Ok) {
            ++failed;
          }
        }
        const std::string_view one =
            i18n::text<Key::CliCheckSingular>(language);
        const std::string_view many = i18n::text<Key::CliCheckPlural>(language);
        if (failed == 0) {
          return i18n::format<Key::CliUnitsPassed>(
              language, envelope.configs.size(),
              noun_for(envelope.configs.size(), one, many));
        }
        return i18n::format<Key::CliUnitsFailedBare>(
            language, failed, envelope.configs.size(), many);
      }
      const std::string_view one = i18n::text<Key::CliCheckSingular>(language);
      const std::string_view many = i18n::text<Key::CliCheckPlural>(language);
      if (!envelope.failed_units.empty()) {
        const usize total = envelope.units_run == 0 ? 1 : envelope.units_run;
        return i18n::format<Key::CliUnitsFailedBare>(
            language, envelope.failed_units.size(), total, many);
      }
      return i18n::format<Key::CliUnitsPassed>(language, 1, one);
    }
    case ReceiptKind::Test: {
      const std::string_view one = i18n::text<Key::CliTestSingular>(language);
      const std::string_view many = i18n::text<Key::CliTestPlural>(language);
      // The named failures are the count: a test that ended its own
      // process is among them but never reached the verdict counts.
      const usize failed = envelope.failed_units.empty()
                               ? envelope.test_failed
                               : envelope.failed_units.size();
      if (failed == 0 && !envelope.test_ended_early) {
        return i18n::format<Key::CliUnitsPassed>(
            language, envelope.test_count,
            noun_for(envelope.test_count, one, many));
      }
      const usize total =
          envelope.units_run == 0 ? envelope.test_count : envelope.units_run;
      return i18n::format<Key::CliUnitsFailedBare>(language, failed, total,
                                                   many);
    }
    case ReceiptKind::Build: {
      // A multi-configuration run reports like a check's: one unit per
      // target, named when it failed.
      if (!envelope.configs.empty()) {
        usize failed = 0;
        for (const ConfigReport& config : envelope.configs) {
          if (config.status != Status::Ok) {
            ++failed;
          }
        }
        const std::string_view one =
            i18n::text<Key::CliTargetSingular>(language);
        const std::string_view many =
            i18n::text<Key::CliTargetPlural>(language);
        if (failed == 0) {
          return i18n::format<Key::CliUnitsBuilt>(
              language, envelope.configs.size(),
              noun_for(envelope.configs.size(), one, many));
        }
        return i18n::format<Key::CliUnitsFailedBare>(
            language, failed, envelope.configs.size(), many);
      }
      const std::string_view one =
          i18n::text<Key::CliPackageSingular>(language);
      const std::string_view many = i18n::text<Key::CliPackagePlural>(language);
      if (!envelope.failed_units.empty()) {
        const usize total = envelope.units_run == 0 ? 1 : envelope.units_run;
        return i18n::format<Key::CliUnitsFailedBare>(
            language, envelope.failed_units.size(), total, many);
      }
      if (envelope.built_project) {
        return i18n::format<Key::CliUnitsBuilt>(
            language, envelope.built_count,
            noun_for(envelope.built_count, one, many));
      }
      if (!envelope.built_name.empty()) {
        return i18n::format<Key::CliUnitsBuilt>(language, 1, one);
      }
      return envelope.output_path;
    }
    case ReceiptKind::Fmt: {
      const std::string_view one = i18n::text<Key::CliFileSingular>(language);
      const std::string_view many = i18n::text<Key::CliFilePlural>(language);
      if (!envelope.failed_units.empty()) {
        const usize total =
            envelope.units_run == 0 ? envelope.file_count : envelope.units_run;
        return i18n::format<Key::CliUnitsFailedBare>(
            language, envelope.failed_units.size(), total, many);
      }
      return i18n::format<Key::CliUnitsFormatted>(
          language, envelope.file_count,
          noun_for(envelope.file_count, one, many));
    }
    case ReceiptKind::Lint: {
      const std::string_view one = i18n::text<Key::CliFileSingular>(language);
      const std::string_view many = i18n::text<Key::CliFilePlural>(language);
      if (!envelope.failed_units.empty()) {
        const usize total =
            envelope.units_run == 0 ? envelope.file_count : envelope.units_run;
        return i18n::format<Key::CliUnitsFailedBare>(
            language, envelope.failed_units.size(), total, many);
      }
      std::string subject = i18n::format<Key::CliUnitsLinted>(
          language, envelope.file_count,
          noun_for(envelope.file_count, one, many));
      subject += ", ";
      append_count(subject, envelope.lint_count,
                   i18n::text<Key::CliLintFindingSingular>(language),
                   i18n::text<Key::CliLintFindingPlural>(language));
      if (envelope.fix_count > 0) {
        subject += ", ";
        append_count(subject, envelope.fix_count,
                     i18n::text<Key::CliLintFixSingular>(language),
                     i18n::text<Key::CliLintFixPlural>(language));
      }
      return subject;
    }
    case ReceiptKind::None: return {};
  }
  return {};
}

// The warnings a check recorded, across the single bag or every
// per-configuration bag: the summary counts them so a run that passed
// with findings does not read as a silent success.
u64 warning_count(const Envelope& envelope) {
  u64 warnings = 0;
  if (envelope.bag != nullptr) {
    warnings += envelope.bag->warning_count();
  }
  for (const ConfigReport& config : envelope.configs) {
    if (config.bag != nullptr) {
      warnings += config.bag->warning_count();
    }
  }
  return warnings;
}

// The receipt's note, in two brackets. The square one holds the facts
// about the subject - what a check read and found, what a build wrote;
// the round one holds the run itself, its configuration and its cost,
// in a fixed order. Either bracket is omitted when its class is empty,
// so a multi-configuration failure reads as a subject with a plain
// parenthetical.
std::string receipt_note(const Envelope& envelope, i18n::Language language) {
  using i18n::Key;
  std::vector<std::string> subject_parts;
  std::vector<std::string> run_parts;
  if (!receipt_held(envelope)) {
    // The failed units name themselves here: a reader of the last line
    // goes at each one's log with the name in hand, and the run facts
    // in the parenthesis stay bounded however many failed.
    std::string names = failed_unit_names(envelope);
    if (!names.empty()) {
      subject_parts.push_back(std::move(names));
    }
  }
  if (envelope.receipt_kind == ReceiptKind::Check && envelope.configs.empty()) {
    std::string counts = check_counts(envelope, language);
    if (!counts.empty()) {
      subject_parts.push_back(std::move(counts));
    }
  }
  if (envelope.receipt_kind == ReceiptKind::Check) {
    const u64 warnings = warning_count(envelope);
    if (warnings > 0) {
      std::string part;
      append_count(part, warnings,
                   i18n::text<Key::CliWarningSingular>(language),
                   i18n::text<Key::CliWarningPlural>(language));
      subject_parts.push_back(std::move(part));
    }
  }
  if (envelope.receipt_kind == ReceiptKind::Build && !envelope.built_project &&
      envelope.output_bytes > 0) {
    std::string size;
    append_size(size, envelope.output_bytes, language);
    subject_parts.push_back(std::move(size));
  }
  if (!envelope.profile_name.empty()) {
    run_parts.push_back(
        i18n::format<Key::CliProfileNote>(language, envelope.profile_name));
  }
  if (envelope.freestanding) {
    run_parts.emplace_back(i18n::text<Key::CliFreestandingWord>(language));
  }
  run_parts.push_back(format_duration(envelope.wall_ns));
  if (envelope.peak_memory_bytes > 0) {
    std::string peak;
    append_size(peak, envelope.peak_memory_bytes, language);
    run_parts.push_back(i18n::format<Key::CliMemoryPeak>(language, peak));
  }
  if (envelope.cache != pipeline::CacheOutcome::Off) {
    run_parts.emplace_back(envelope.cache == pipeline::CacheOutcome::Hit
                               ? i18n::text<Key::CliCacheHit>(language)
                               : i18n::text<Key::CliCacheMiss>(language));
  }
  if (envelope.test_ended_early) {
    run_parts.emplace_back(i18n::text<Key::CliStoppedEarly>(language));
  }
  const auto join = [](const std::vector<std::string>& parts) {
    std::string joined;
    for (usize i = 0; i < parts.size(); ++i) {
      if (i != 0) {
        joined += ", ";
      }
      joined += parts[i];
    }
    return joined;
  };
  std::string note;
  if (!subject_parts.empty()) {
    note += '[';
    note += join(subject_parts);
    note += "] ";
  }
  note += '(';
  note += join(run_parts);
  note += ')';
  return note;
}

// A run's wall time covers the program's own execution, so a duration
// beside it would be reporting the program as the build. Every other
// outcome measures the compiler alone, and says so.
bool note_has_duration(const Envelope& envelope) {
  return envelope.outcome != Outcome::Ran;
}

// The subject of a result line: what was written, what was created, or
// what was counted.
std::string result_subject(const Envelope& envelope, i18n::Language language) {
  using i18n::Key;
  if (envelope.receipt_kind != ReceiptKind::None) {
    return receipt_subject(envelope, language);
  }
  switch (envelope.outcome) {
    case Outcome::Failed:
      return has_test_summary(envelope) ? receipt_subject(envelope, language)
                                        : std::string();
    case Outcome::CreatedPackage: {
      std::string subject = i18n::format<Key::CliPackageCreatedAt>(
          language, envelope.package_name, envelope.package_dir);
      if (!envelope.project_name.empty()) {
        subject += i18n::format<Key::CliPackageAddedToProject>(
            language, envelope.project_name);
      }
      return subject;
    }
    case Outcome::CreatedProject:
      return i18n::format<Key::CliPackageCreatedAt>(
          language, envelope.package_name, envelope.package_dir);
    case Outcome::Checked: return check_counts(envelope, language);
    case Outcome::Cleaned: {
      // One directory reads as the path it was; several read as the
      // count, because a receipt that lists every path of a project
      // member's clean stops being scannable.
      if (envelope.clean_paths.empty()) {
        return std::string(i18n::text<Key::CliCleanNothing>(language));
      }
      if (envelope.clean_paths.size() == 1) {
        return envelope.clean_paths.front().path;
      }
      std::string subject;
      append_count(subject, envelope.clean_paths.size(),
                   i18n::text<Key::CliCleanDirectory>(language),
                   i18n::text<Key::CliCleanDirectories>(language));
      return subject;
    }
    case Outcome::Formatted: {
      std::string subject;
      append_count(subject, envelope.file_count,
                   i18n::text<Key::CliFileSingular>(language),
                   i18n::text<Key::CliFilePlural>(language));
      return subject;
    }
    // The formatted source already left on standard output; a subject
    // after it would read as part of the source.
    case Outcome::Piped: return {};
    case Outcome::Linted: {
      std::string subject;
      if (envelope.file_count > 0) {
        append_count(subject, envelope.file_count,
                     i18n::text<Key::CliFileSingular>(language),
                     i18n::text<Key::CliFilePlural>(language));
        subject += ", ";
      }
      append_count(subject, envelope.lint_count,
                   i18n::text<Key::CliLintFindingSingular>(language),
                   i18n::text<Key::CliLintFindingPlural>(language));
      if (envelope.fix_count > 0) {
        subject += ", ";
        append_count(subject, envelope.fix_count,
                     i18n::text<Key::CliLintFixSingular>(language),
                     i18n::text<Key::CliLintFixPlural>(language));
      }
      strip_trailing_separator(subject);
      return subject;
    }
    case Outcome::Tested: return receipt_subject(envelope, language);
    case Outcome::Listed: {
      std::string subject;
      append_count(subject, envelope.test_count,
                   i18n::text<Key::CliTestSingular>(language),
                   i18n::text<Key::CliTestPlural>(language));
      return subject;
    }
    // A build that read a manifest names what it built, with the
    // counts behind it; anything else names the path it wrote.
    case Outcome::Built:
      if (!envelope.built_name.empty()) {
        const std::string_view kind =
            envelope.built_project
                ? i18n::text<Key::CliProjectWord>(language)
                : i18n::text<Key::CliPackageSingular>(language);
        std::string subject{kind};
        subject += ' ';
        subject += envelope.built_name;
        subject += " (";
        append_count(subject, envelope.built_count,
                     envelope.built_project
                         ? i18n::text<Key::CliPackageSingular>(language)
                         : i18n::text<Key::CliTargetSingular>(language),
                     envelope.built_project
                         ? i18n::text<Key::CliPackagePlural>(language)
                         : i18n::text<Key::CliTargetPlural>(language));
        subject += ')';
        return subject;
      }
      return envelope.output_path;
    case Outcome::Compiled:
    case Outcome::Ran: return envelope.output_path;
  }
  return {};
}

// The note after the subject: what was written, how long it took, and
// how much memory the run held at its peak. The peak is left out when
// the platform cannot measure it, which reads as "not measured" rather
// than as zero.
std::string result_note(const Envelope& envelope, i18n::Language language) {
  if (envelope.receipt_kind != ReceiptKind::None) {
    return receipt_note(envelope, language);
  }
  std::string note;
  // The bytes a clean frees are a fact about the paths, not a cost of
  // the run, so they sit in the subject's brackets the way a build's
  // written size does. A dry run frees nothing, and says so in the run
  // metadata instead: the word leads the parens, where a caveat reads
  // before the costs it qualifies.
  if (envelope.outcome == Outcome::Cleaned && envelope.output_bytes > 0) {
    note += '[';
    append_size(note, envelope.output_bytes, language);
    note += "] ";
  }
  note += '(';
  if (envelope.clean_dry_run) {
    note += i18n::text<i18n::Key::CliDryRunWord>(language);
    note += ", ";
  }
  if (envelope.gitignore_appended) {
    note += i18n::text<i18n::Key::CliGitignoreAppended>(language);
    note += ", ";
  } else if (envelope.gitignore_already_ignored) {
    note += i18n::text<i18n::Key::CliGitignoreIgnored>(language);
    note += ", ";
  }
  if (envelope.kept_config_files == 1) {
    note += i18n::text<i18n::Key::CliConfigKeptOne>(language);
    note += ", ";
  } else if (envelope.kept_config_files > 1) {
    note += i18n::format<i18n::Key::CliConfigKeptMany>(
        language, envelope.kept_config_files);
    note += ", ";
  }
  note += format_duration(envelope.wall_ns);
  if (note_has_duration(envelope) && envelope.peak_memory_bytes > 0) {
    std::string peak;
    append_size(peak, envelope.peak_memory_bytes, language);
    note += ", ";
    note += i18n::format<i18n::Key::CliMemoryPeak>(language, peak);
  }
  // A quiet default stays quiet the way an unmeasured peak does: only a
  // consulted cache names its outcome.
  if (envelope.cache != pipeline::CacheOutcome::Off) {
    note += ", ";
    note += envelope.cache == pipeline::CacheOutcome::Hit
                ? i18n::format<i18n::Key::CliCacheHit>(language)
                : i18n::format<i18n::Key::CliCacheMiss>(language);
  }
  note += ')';
  return note;
}

// The verb, the subject, and the note, laid out in columns. The one
// place a result line is built, so the text report and the JSON
// `summary` cannot drift apart.
void render_result_line_internal(std::string& out,
                                 const Envelope& envelope,
                                 bool color,
                                 bool newline,
                                 i18n::Language language) {
  const std::string_view verb = verb_for(envelope, language);
  const std::string subject = result_subject(envelope, language);
  const bool scaffolds = envelope.outcome == Outcome::CreatedPackage ||
                         envelope.outcome == Outcome::CreatedProject;
  render_labelled(out, verb, subject, !scaffolds, color, false,
                  receipt_held(envelope));

  if (envelope.receipt_kind != ReceiptKind::None ||
      note_has_duration(envelope)) {
    out.append("  ");
    const std::string note = result_note(envelope, language);
    if (color) {
      append_dim(out, note);
    } else {
      out.append(note);
    }
  }
  if (newline) {
    out.push_back('\n');
  }
}

// The same line without colour and without its newline, which is what a
// JSON document carries: a reader wants the sentence, not the layout.
std::string result_line(const Envelope& envelope, i18n::Language language) {
  std::string line;
  render_result_line_internal(line, envelope, false, false, language);
  return line;
}

}  // namespace

// Styling helpers shared with build/test progress reports.
// Bold bright green for the verb, underline for what it acted on, dim for the
// note. The same palette the diagnostic renderer uses, so a result line and a
// diagnostic agree about what a colour means.
void append_bold_bright_green(std::string& out, std::string_view text) {
  out.append(term::BOLD);
  out.append(term::FG_BRIGHT_GREEN);
  out.append(text);
  out.append(term::RESET);
}

void append_underline(std::string& out, std::string_view text) {
  out.append(term::UNDERLINE);
  out.append(text);
  out.append(term::RESET);
}

void append_dim(std::string& out, std::string_view text) {
  out.append(term::DIM);
  out.append(text);
  out.append(term::RESET);
}

void append_red(std::string& out, std::string_view text) {
  out.append(term::FG_RED);
  out.append(text);
  out.append(term::RESET);
}

// A verb and its subject, in the column every result line uses. The
// verb's colour is the run's verdict: a failing summary opens red, a
// passing one green, so a scan reads the outcome from the word and the
// colour together.
void render_labelled(std::string& out,
                     std::string_view verb,
                     std::string_view subject,
                     bool pad_verb,
                     bool color,
                     bool newline,
                     bool success) {
  if (color) {
    if (success) {
      append_bold_bright_green(out, verb);
    } else {
      out.append(term::BOLD);
      out.append(term::FG_RED);
      out.append(verb);
      out.append(term::RESET);
    }
  } else {
    out.append(verb);
  }
  if (!pad_verb) {
    // `Created package` is longer than the column and says something
    // else entirely, so it takes the column with it.
    if (!subject.empty()) {
      out.push_back(' ');
    }
  } else {
    // The subject starts at the same column on every line, so a session
    // reads as a table. A subject is never padded: a path's width is
    // unbounded and padding it would push the note off the screen.
    const usize width = verb.size();
    out.append(width < VERB_COLUMN ? VERB_COLUMN - width : 1, ' ');
  }
  if (subject.empty()) {
    if (newline) {
      out.push_back('\n');
    }
    return;
  }
  if (color) {
    append_underline(out, subject);
  } else {
    out.append(subject);
  }
  if (newline) {
    out.push_back('\n');
  }
}

void announce(const Logger& err,
              std::string_view verb,
              std::string_view subject,
              const diag::RenderOptions& options) {
  std::string line;
  render_labelled(line, verb, subject, true, options.color, true);
  err.block(line);
}

void report_unit(const Logger& err,
                 std::string_view name,
                 u64 duration_ns,
                 bool failed,
                 const diag::RenderOptions& options) {
  std::string body(name);
  body += " (";
  body += format_duration(duration_ns);
  body += ')';
  std::string line;
  if (options.color) {
    append_dim(line, body);
  } else {
    line = body;
  }
  if (failed) {
    line += "  ";
    const std::string_view word =
        i18n::text<i18n::Key::CliTestVerdictFailed>(options.language);
    if (options.color) {
      append_red(line, word);
    } else {
      line.append(word);
    }
  }
  line += '\n';
  err.block(line);
}

std::optional<ManifestSubject> manifest_subject(
    pipeline::PipelineContext& ctx,
    const pipeline::ManifestProbe& found,
    i18n::Language language) {
  const std::optional<std::string_view> bytes =
      ctx.sources.bytes(found.manifest);
  if (!bytes.has_value()) {
    return std::nullopt;
  }
  // A throwaway bag and arena: the subject is read for the announce
  // line only, and the command's own run reports a manifest it cannot
  // read through the bag it keeps.
  mem::Arena arena;
  arena.reserve(1u << 20);
  diag::DiagBag throwaway(arena, ctx.bag.language());
  ManifestSubject subject;
  if (pkg::probe_manifest_kind(*bytes) == pkg::ManifestKind::Project) {
    base::Result<pkg::ProjectManifest, diag::Reported> parsed =
        pkg::parse_project_manifest(*bytes, found.manifest_name, found.manifest,
                                    throwaway, arena);
    if (parsed.is_err()) {
      return std::nullopt;
    }
    const pkg::ProjectManifest manifest = std::move(parsed).unwrap();
    subject.project = true;
    subject.name = pipeline::project_spelling(manifest);
    subject.display =
        std::string(i18n::text<i18n::Key::CliProjectWord>(language)) + ' ' +
        subject.name;
    for (u32 i = 0; i < manifest.package_count; ++i) {
      subject.members.emplace_back(manifest.packages[i]);
    }
    return subject;
  }
  base::Result<pkg::PackageManifest, diag::Reported> parsed =
      pkg::parse_manifest(*bytes, found.manifest_name, found.manifest,
                          throwaway, arena);
  if (parsed.is_err()) {
    return std::nullopt;
  }
  const pkg::PackageManifest manifest = std::move(parsed).unwrap();
  subject.name = std::string(manifest.name);
  subject.display =
      std::string(i18n::text<i18n::Key::CliPackageSingular>(language)) + ' ' +
      subject.name;
  return subject;
}

u64 elapsed_ns_since(std::chrono::steady_clock::time_point start) {
  const std::chrono::steady_clock::duration elapsed =
      std::chrono::steady_clock::now() - start;
  return static_cast<u64>(elapsed.count());
}

void record_output(const std::string& output, Envelope& envelope) {
  envelope.output_path = output;
  const isize size = io::file_size(output);
  if (size > 0) {
    envelope.output_bytes = static_cast<u64>(size);
  }
}

// The most diagnostics one bag prints to a terminal. Past this the
// text stops being readable; the JSON document still carries every
// diagnostic, so the note points there rather than pretending the run
// was quiet.
constexpr u32 MAX_RENDERED_DIAGNOSTICS = 100;

// Composes the note that follows a bag whose arena was spent. It is
// written here rather than emitted into the bag, which has no room left
// by definition; the caller keeps the text alive while it renders.
std::string render_bag_diagnostics(const diag::DiagBag& bag,
                                   const source::SourceManager& sources,
                                   const diag::RenderOptions& options) {
  std::string out;
  // One index for the whole bag: a file that reports several diagnostics
  // counts its lines once rather than once per diagnostic.
  diag::LineIndex lines;
  u32 shown = 0;
  u32 hidden = 0;
  bag.for_each([&](const diag::Diagnostic& diagnostic) {
    if (shown < MAX_RENDERED_DIAGNOSTICS) {
      append_diagnostic_text(out, diagnostic, sources, lines, options);
      ++shown;
    } else {
      ++hidden;
    }
  });
  if (hidden > 0) {
    const std::string note =
        i18n::format<i18n::Key::RenderDiagnosticsTruncated>(options.language,
                                                            shown);
    append_diagnostic_text(out, diag::message(diag::Severity::Note, note),
                           options);
  }
  const u32 dropped = bag.dropped_count();
  if (dropped > 0) {
    const std::string note =
        diag::dropped_diagnostics_note(dropped, options.language);
    append_diagnostic_text(out, diag::message(diag::Severity::Note, note),
                           options);
  }
  return out;
}

std::string render_diagnostics(const Envelope& envelope,
                               const diag::RenderOptions& options) {
  std::string out;
  // A check that streamed each configuration as it finished has
  // already written these diagnostics; writing them again would
  // repeat every one.
  if (envelope.diagnostics_streamed) {
    return out;
  }
  if (envelope.bag != nullptr && envelope.sources != nullptr) {
    out += render_bag_diagnostics(*envelope.bag, *envelope.sources, options);
  }
  if (envelope.failure.has_value()) {
    append_diagnostic_text(out, *envelope.failure, options);
  }
  return out;
}

std::string render_result_line(const Envelope& envelope,
                               const diag::RenderOptions& options) {
  std::string out;
  render_result_line_internal(out, envelope, options.color, true,
                              options.language);
  return out;
}

std::string render_result(const Envelope& envelope,
                          const diag::RenderOptions& options,
                          bool quiet) {
  std::string out;
  // A test run that failed has an Error status, but its summary is a
  // result rather than a diagnostic: the one line a reader tails says
  // how many tests ran and how many of them passed.
  if (!quiet && (envelope.receipt_kind != ReceiptKind::None ||
                 envelope.status == Status::Ok || has_test_summary(envelope) ||
                 !envelope.configs.empty())) {
    // A run already announced itself before the program started, and a
    // second line after the program's own output would sit below that
    // output and read as more of it. A command that piped its result to
    // standard output is in the same position. The exit code is the
    // result, and the caller has it.
    if (envelope.outcome != Outcome::Ran &&
        envelope.outcome != Outcome::Piped) {
      render_result_line_internal(out, envelope, options.color, true,
                                  options.language);
    }
  }
  append_trace_text(out, envelope, options.color);
  return out;
}

void report(const Logger& out,
            const Logger& err,
            const Envelope& envelope,
            term::ColorMode color_mode,
            i18n::Language language,
            bool json,
            bool quiet) {
  if (json) {
    // A command that piped its result to standard output wrote that
    // document itself - a rule listing is one - and a second document
    // beside it would leave the stream unparsable.
    if (envelope.outcome == Outcome::Piped) {
      return;
    }
    // One document, and it carries the diagnostics inside it, so a reader
    // has one thing to parse whatever the command did.
    out.block(render_json(envelope, language));
    return;
  }
  const diag::RenderOptions for_err{
      .color = term::console_color_style(term::Stream::Stderr, color_mode) !=
               term::ColorStyle::Off,
      .language = language,
      .path_base = envelope.path_base,
      .configuration = envelope.configuration,
  };
  const diag::RenderOptions for_out{
      .color = term::console_color_style(term::Stream::Stdout, color_mode) !=
               term::ColorStyle::Off,
      .language = language,
      .path_base = envelope.path_base,
      .configuration = envelope.configuration,
  };
  // Diagnostics first, so a reader watching a terminal reads the
  // complaints before the summary that follows them.
  const std::string diagnostics = render_diagnostics(envelope, for_err);
  if (!diagnostics.empty()) {
    err.block(diagnostics);
  }
  const std::string result = render_result(envelope, for_out, quiet);
  if (!result.empty()) {
    out.block(result);
  }
}

void append_configuration_json(std::string& out,
                               const diag::ConfigurationView& configuration) {
  const auto append_field = [&out](std::string_view name,
                                   std::string_view value) {
    out += ',';
    out += '"';
    out += name;
    out += R"(":)";
    if (value.empty()) {
      out += "null";
    } else {
      append_json_string(out, value);
    }
  };
  out += '{';
  out += R"("target":)";
  if (configuration.target.empty()) {
    out += "null";
  } else {
    append_json_string(out, configuration.target);
  }
  append_field("backend", configuration.backend);
  append_field("output_kind", configuration.output_kind);
  append_field("profile", configuration.profile);
  append_field("linker", configuration.linker);
  append_field("output", configuration.output);
  out += '}';
}

bool has_configuration(const diag::ConfigurationView& configuration) {
  return !configuration.target.empty() || !configuration.backend.empty() ||
         !configuration.output_kind.empty() || !configuration.profile.empty() ||
         !configuration.linker.empty() || !configuration.output.empty();
}

void append_command_json(std::string& out,
                         const std::optional<std::string_view>& command) {
  if (command.has_value()) {
    append_json_string(out, *command);
  } else {
    out += "null";
  }
}

std::string render_configs_json(const Envelope& envelope,
                                i18n::Language language) {
  // The verb decides the outcome a configuration names and whether the
  // entry carries what the run wrote (`build`) or only what it read
  // (`check`).
  const bool built = envelope.outcome == Outcome::Built;
  std::string out;
  out += R"({"version":2,"command":)";
  append_command_json(out, envelope.command);
  out += R"(,"status":)";
  append_json_string(out, envelope.status == Status::Ok ? "ok" : "error");
  out += R"(,"outcome":)";
  append_json_string(out, outcome_name(envelope.outcome));
  out += R"(,"configurations":[)";
  bool first = true;
  for (const ConfigReport& config : envelope.configs) {
    if (!first) {
      out += ',';
    }
    first = false;
    out += R"({"target":)";
    append_json_string(out, config.target);
    out += R"(,"status":")";
    out += config.status == Status::Ok ? "ok" : "error";
    out += R"(","outcome":)";
    append_json_string(out, outcome_name(envelope.outcome));
    if (built) {
      out += R"(,"cache":)";
      switch (config.cache) {
        case pipeline::CacheOutcome::Hit: append_json_string(out, "hit"); break;
        case pipeline::CacheOutcome::Miss:
          append_json_string(out, "miss");
          break;
        case pipeline::CacheOutcome::Off: append_json_string(out, "off"); break;
      }
      out += R"(,"output_path":)";
      if (config.output_path.empty()) {
        out += "null";
      } else {
        append_json_string(out, config.output_path);
      }
    }
    out += R"(,"stats":{"files":)";
    append_json_number(out, config.file_count);
    out += R"(,"modules":)";
    append_json_number(out, config.module_count);
    out += R"(,"functions":)";
    append_json_number(out, config.function_count);
    if (built) {
      out += R"(,"output_bytes":)";
      append_json_number(out, config.output_bytes);
    }
    out += R"(},"configuration":)";
    diag::ConfigurationView configuration = envelope.configuration;
    configuration.target = config.target;
    append_configuration_json(out, configuration);
    out += R"(,"diagnostics":)";
    const diag::RenderOptions options{
        .path_base = envelope.path_base,
        .configuration = configuration,
    };
    diag::append_diagnostics_json(out, config.bag, config.sources, language,
                                  nullptr, options);
    out += '}';
  }
  out += "]}\n";
  return out;
}

std::string render_json(const Envelope& envelope, i18n::Language language) {
  if (!envelope.configs.empty()) {
    return render_configs_json(envelope, language);
  }
  std::string out;
  out += R"({"version":2,"command":)";
  append_command_json(out, envelope.command);
  out += R"(,"status":)";
  append_json_string(out, envelope.status == Status::Ok ? "ok" : "error");
  // The outcome is the machine-readable half: a stable name a tool
  // matches on, rather than the sentence a human reads.
  out += R"(,"outcome":)";
  append_json_string(out, outcome_name(envelope.outcome));
  // Always present like the statistics: a reader indexes one shape on
  // every command, and `check` is the only verb that answers off.
  out += R"(,"cache":)";
  switch (envelope.cache) {
    case pipeline::CacheOutcome::Hit: append_json_string(out, "hit"); break;
    case pipeline::CacheOutcome::Miss: append_json_string(out, "miss"); break;
    case pipeline::CacheOutcome::Off: append_json_string(out, "off"); break;
  }
  out += R"(,"summary":)";
  if (envelope.receipt_kind != ReceiptKind::None) {
    append_json_string(out, result_line(envelope, language));
  } else if (envelope.status != Status::Ok) {
    if (!envelope.failure.has_value()) {
      out += "null";
    } else {
      append_json_string(out, envelope.failure->message);
    }
  } else {
    append_json_string(out, result_line(envelope, language));
  }
  out += R"(,"output_path":)";
  if (envelope.output_path.empty()) {
    out += "null";
  } else {
    append_json_string(out, envelope.output_path);
  }
  out += R"(,"link_sdk":)";
  if (envelope.link_sdk_path.empty()) {
    out += "null";
  } else {
    append_json_string(out, envelope.link_sdk_path);
  }
  if (envelope.outcome == Outcome::Cleaned) {
    // What the clean removed (or would remove): one entry per
    // directory, so a tool reads the same list the text report names.
    out += R"(,"paths":[)";
    bool first = true;
    for (const CleanedPath& path : envelope.clean_paths) {
      if (!first) {
        out += ',';
      }
      first = false;
      out += R"({"path":)";
      append_json_string(out, path.path);
      out += R"(,"bytes":)";
      append_json_number(out, path.bytes);
      out += '}';
    }
    out += R"(],"dry_run":)";
    out += envelope.clean_dry_run ? "true" : "false";
  }
  out += R"(,"subject":)";
  const std::string subject = result_subject(envelope, language);
  if (subject.empty()) {
    out += "null";
  } else {
    append_json_string(out, subject);
  }
  // The statistics are flat and always present, so a reader indexes them
  // without first finding out which command ran.
  out += R"(,"stats":)";
  out += R"({"files":)";
  append_json_number(out, envelope.file_count);
  out += R"(,"modules":)";
  append_json_number(out, envelope.module_count);
  out += R"(,"functions":)";
  append_json_number(out, envelope.function_count);
  out += R"(,"findings":)";
  append_json_number(out, envelope.lint_count);
  out += R"(,"fixes":)";
  append_json_number(out, envelope.fix_count);
  out += R"(,"tests":)";
  append_json_number(out, envelope.test_count);
  out += R"(,"test_failures":)";
  append_json_number(out, envelope.test_failed);
  out += R"(,"test_ended_early":)";
  out += envelope.test_ended_early ? "true" : "false";
  out += R"(,"output_bytes":)";
  append_json_number(out, envelope.output_bytes);
  out += R"(,"wall_ns":)";
  append_json_number(out, envelope.wall_ns);
  out += R"(,"peak_memory_bytes":)";
  append_json_number(out, envelope.peak_memory_bytes);
  out += '}';
  out += R"(,"configuration":)";
  if (has_configuration(envelope.configuration)) {
    append_configuration_json(out, envelope.configuration);
  } else {
    out += "null";
  }
  out += R"(,"diagnostics":)";
  // A reader of the document wants every error in one array, so a
  // failure the envelope carries counts as one more rather than as a
  // summary that no other failure has.
  const diag::RenderOptions diagnostic_options{
      .path_base = envelope.path_base,
      .configuration = envelope.configuration,
  };
  diag::append_diagnostics_json(
      out, envelope.bag, envelope.sources, language,
      envelope.failure.has_value() ? &*envelope.failure : nullptr,
      diagnostic_options);
  // A listing names its tests, so a tool reads them from the document
  // rather than from the lines a human reads. A run reports them one
  // verdict at a time on standard error instead.
  if (!envelope.test_labels.empty()) {
    out += R"(,"test_labels":[)";
    bool first = true;
    for (const std::string& label : envelope.test_labels) {
      if (!first) {
        out.push_back(',');
      }
      first = false;
      append_json_string(out, label);
    }
    out.push_back(']');
  }
  out += '}';
  out.push_back('\n');
  return out;
}

std::string render_trace_json(const Envelope& envelope) {
  std::string out = R"({"traceEvents":[)";
  if (envelope.trace.profiler != nullptr &&
      (!envelope.trace.events.empty() ||
       !envelope.trace.memory_samples.empty())) {
    append_trace_events_json(out, envelope);
  }
  out += "]}\n";
  return out;
}

}  // namespace cli
