// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "cli/fmt_command.h"

#include <algorithm>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cli/cli_config.h"
#include "cli/output.h"
#include "cli/result_code.h"
#include "cli/stdin.h"
#include "diag/bag.h"
#include "diag/diagnostic.h"
#include "fmt/formatter.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/io/io_util.h"
#include "i18n/messages.h"
#include "path/path.h"
#include "pipeline/artifact.h"
#include "pipeline/pipeline.h"
#include "pipeline/pipeline_context.h"
#include "pkg/manifest.h"
#include "source/source.h"

namespace cli {

namespace {

constexpr std::string_view STDIN_NAME = "<stdin>";

bool excluded(const std::string& path,
              const std::vector<std::string_view>& suffixes) {
  for (std::string_view suffix : suffixes) {
    if (!suffix.empty() && path.size() >= suffix.size() &&
        path.compare(path.size() - suffix.size(), suffix.size(), suffix) == 0) {
      return true;
    }
  }
  return false;
}

std::vector<std::string> split_lines(const std::string& text) {
  std::vector<std::string> out;
  usize start = 0;
  while (true) {
    const usize pos = text.find('\n', start);
    if (pos == std::string::npos) {
      out.push_back(text.substr(start));
      break;
    }
    out.push_back(text.substr(start, pos - start));
    start = pos + 1;
  }
  return out;
}

// The lines a diff compares: a final newline ends the last line rather
// than starting an empty one, so the hunk a change at the end of the
// file falls in does not claim a line that is not there.
std::vector<std::string> diff_lines(const std::string& text) {
  std::vector<std::string> lines = split_lines(text);
  if (!text.empty() && text.back() == '\n') {
    lines.pop_back();
  }
  return lines;
}

// One step of the edit script: a line both layouts share, one only the
// original has, or one only the formatted layout has. line indexes the
// original for Keep and Delete and the formatted layout for Insert.
struct Edit {
  enum class Kind : u8 { Keep, Delete, Insert };
  Kind kind = Kind::Keep;
  usize line = 0;
};

// The lines of either side a hunk carries around its changes. Two
// changes closer than twice this share one hunk, or the hunks would
// print the same lines twice.
constexpr usize DIFF_CONTEXT = 3;

// The lines of either side a change moves through, found as the shortest
// script that rewrites one layout into the other. A table of shared runs
// answers for the sizes a reader compares by hand; anything larger is
// walked along its diagonals, whose cost follows the changes rather than
// the lines around them.
constexpr usize DIFF_TABLE_CELLS = static_cast<usize>(1) << 20;
// Steps the diagonal walk takes over a whole file before the two sides
// read as unrelated, and the deepest diagonal it follows at all: each
// step keeps the row it started from, so the walk's memory follows the
// changes too.
constexpr usize DIFF_WALK_STEPS = static_cast<usize>(1) << 25;
constexpr usize DIFF_WALK_DEPTH = static_cast<usize>(1) << 10;

// table[i][j] is the length of the longest run of lines the two layouts
// share from old_lines[i] and new_lines[j] on, held as one flat row of
// u32 because no run is longer than the shorter side.
std::vector<Edit> table_script(const std::vector<std::string>& old_lines,
                               const std::vector<std::string>& new_lines) {
  const usize n = old_lines.size();
  const usize m = new_lines.size();
  const usize width = m + 1;
  std::vector<u32> table((n + 1) * width, 0);
  for (usize i = n; i-- > 0;) {
    const usize row = i * width;
    const usize next = (i + 1) * width;
    for (usize j = m; j-- > 0;) {
      table[row + j] = old_lines[i] == new_lines[j]
                           ? table[next + j + 1] + 1
                           : std::max(table[next + j], table[row + j + 1]);
    }
  }
  std::vector<Edit> script;
  script.reserve(n + m);
  usize i = 0;
  usize j = 0;
  while (i < n || j < m) {
    if (i < n && j < m && old_lines[i] == new_lines[j]) {
      script.push_back(Edit{Edit::Kind::Keep, i});
      ++i;
      ++j;
    } else if (j < m && (i == n || table[i * width + j + 1] >
                                       table[(i + 1) * width + j])) {
      script.push_back(Edit{Edit::Kind::Insert, j});
      ++j;
    } else {
      script.push_back(Edit{Edit::Kind::Delete, i});
      ++i;
    }
  }
  return script;
}

// Myers' diagonal walk: step d holds how far each diagonal reaches within
// d edits, and every step keeps the row it started from so the script can
// be read back out of it. False means the sides need more edits than a
// file this size is worth walking.
bool walk_script(const std::vector<std::string>& old_lines,
                 const std::vector<std::string>& new_lines,
                 std::vector<Edit>& script) {
  const isize n = static_cast<isize>(old_lines.size());
  const isize m = static_cast<isize>(new_lines.size());
  const isize reach = n + m;
  const isize offset = reach + 1;
  std::vector<i32> furthest(static_cast<usize>(2 * reach + 3), 0);
  std::vector<std::vector<i32>> rows;
  const isize depth = std::min<isize>(
      static_cast<isize>(DIFF_WALK_DEPTH),
      static_cast<isize>(DIFF_WALK_STEPS) / std::max<isize>(1, reach));
  isize last = -1;
  for (isize d = 0; d <= depth && last < 0; ++d) {
    rows.emplace_back(furthest.begin() + (offset - d - 1),
                      furthest.begin() + (offset + d + 2));
    for (isize k = -d; k <= d; k += 2) {
      isize x = k == -d || (k != d &&
                            furthest[offset + k - 1] < furthest[offset + k + 1])
                    ? furthest[offset + k + 1]
                    : furthest[offset + k - 1] + 1;
      isize y = x - k;
      while (x < n && y < m &&
             old_lines[static_cast<usize>(x)] ==
                 new_lines[static_cast<usize>(y)]) {
        ++x;
        ++y;
      }
      furthest[offset + k] = static_cast<i32>(x);
      if (x >= n && y >= m) {
        last = d;
        break;
      }
    }
  }
  if (last < 0) {
    return false;
  }
  script.reserve(static_cast<usize>(n + m));
  isize x = n;
  isize y = m;
  for (isize d = last; d >= 0; --d) {
    const std::vector<i32>& row = rows[static_cast<usize>(d)];
    const isize row_offset = d + 1;
    const isize k = x - y;
    const isize prev_k =
        k == -d || (k != d && row[row_offset + k - 1] < row[row_offset + k + 1])
            ? k + 1
            : k - 1;
    const isize prev_x = row[row_offset + prev_k];
    const isize prev_y = prev_x - prev_k;
    while (x > prev_x && y > prev_y) {
      --x;
      --y;
      script.push_back(Edit{Edit::Kind::Keep, static_cast<usize>(x)});
    }
    if (d > 0) {
      if (x == prev_x) {
        --y;
        script.push_back(Edit{Edit::Kind::Insert, static_cast<usize>(y)});
      } else {
        --x;
        script.push_back(Edit{Edit::Kind::Delete, static_cast<usize>(x)});
      }
    }
    x = prev_x;
    y = prev_y;
  }
  std::reverse(script.begin(), script.end());
  return true;
}

// A layout rewritten past what a walk can follow: the lines both start
// with are kept and the rest of the file reads as one replacement.
std::vector<Edit> replacement_script(
    const std::vector<std::string>& old_lines,
    const std::vector<std::string>& new_lines) {
  const usize n = old_lines.size();
  const usize m = new_lines.size();
  std::vector<Edit> script;
  script.reserve(n + m);
  usize kept = 0;
  while (kept < n && kept < m && old_lines[kept] == new_lines[kept]) {
    script.push_back(Edit{Edit::Kind::Keep, kept});
    ++kept;
  }
  for (usize k = kept; k < n; ++k) {
    script.push_back(Edit{Edit::Kind::Delete, k});
  }
  for (usize k = kept; k < m; ++k) {
    script.push_back(Edit{Edit::Kind::Insert, k});
  }
  return script;
}

std::vector<Edit> edit_script(const std::vector<std::string>& old_lines,
                              const std::vector<std::string>& new_lines) {
  const usize n = old_lines.size();
  const usize m = new_lines.size();
  if (n + 1 <= DIFF_TABLE_CELLS / (m + 1)) {
    return table_script(old_lines, new_lines);
  }
  std::vector<Edit> script;
  if (walk_script(old_lines, new_lines, script)) {
    return script;
  }
  return replacement_script(old_lines, new_lines);
}

void print_diff(const std::string& path,
                const std::string& original,
                const std::string& formatted) {
  const std::string diff = render_diff(path, original, formatted);
  if (!diff.empty()) {
    io::write(io::STDOUT_FD, diff.data(), diff.size());
  }
}

// Every source under the package root, not only the ones the entry
// reaches and the ones spelling already parses: a formatter works on
// the files a reader has, whatever state they are in. A nested
// package is its own tree, so the walk stops at one. The walk lists
// names and reads none of them: a source kept mapped by the source
// manager cannot be truncated, which Windows refuses outright.
base::Result<std::vector<std::string>, diag::Reported> collect_package_files(
    pipeline::PipelineContext& ctx,
    std::string_view root,
    const std::vector<std::string_view>& excludes) {
  base::Result<pipeline::DiscoveredSourcePaths, diag::Reported> discovered =
      pipeline::discover_source_paths(root, ctx.bag);
  if (discovered.is_err()) {
    return base::make_err(diag::Reported{});
  }
  std::vector<std::string> out;
  for (std::string& path : std::move(discovered).unwrap().files) {
    if (excluded(path, excludes)) {
      continue;
    }
    out.push_back(std::move(path));
  }
  return base::make_ok(std::move(out));
}

}  // namespace

// A unified diff of the two layouts, or nothing when they agree. Each
// hunk is a run of changes widened by the context it is read in, so a
// rewrite that touches two regions apart reports both instead of one
// block claiming every line between them changed.
std::string render_diff(std::string_view path,
                        std::string_view original,
                        std::string_view formatted) {
  const std::vector<std::string> old_lines = diff_lines(std::string(original));
  const std::vector<std::string> new_lines = diff_lines(std::string(formatted));
  const std::vector<Edit> script = edit_script(old_lines, new_lines);
  std::vector<usize> changes;
  for (usize k = 0; k < script.size(); ++k) {
    if (script[k].kind != Edit::Kind::Keep) {
      changes.push_back(k);
    }
  }
  std::string out;
  if (changes.empty()) {
    return out;
  }
  out += "--- " + std::string(path) + "\n";
  out += "+++ " + std::string(path) + "\n";
  usize read = 0;
  while (read < changes.size()) {
    usize last = read;
    while (last + 1 < changes.size() &&
           changes[last + 1] - changes[last] <= 2 * DIFF_CONTEXT) {
      ++last;
    }
    const usize begin =
        changes[read] > DIFF_CONTEXT ? changes[read] - DIFF_CONTEXT : 0;
    const usize end = std::min(script.size(), changes[last] + 1 + DIFF_CONTEXT);
    usize old_before = 0;
    usize new_before = 0;
    usize old_count = 0;
    usize new_count = 0;
    for (usize k = 0; k < end; ++k) {
      const Edit::Kind kind = script[k].kind;
      if (k < begin) {
        if (kind != Edit::Kind::Insert) {
          ++old_before;
        }
        if (kind != Edit::Kind::Delete) {
          ++new_before;
        }
        continue;
      }
      if (kind != Edit::Kind::Insert) {
        ++old_count;
      }
      if (kind != Edit::Kind::Delete) {
        ++new_count;
      }
    }
    out += "@@ -" + std::to_string(old_before + 1) + "," +
           std::to_string(old_count) + " +" + std::to_string(new_before + 1) +
           "," + std::to_string(new_count) + " @@\n";
    for (usize k = begin; k < end; ++k) {
      const Edit& edit = script[k];
      switch (edit.kind) {
        case Edit::Kind::Keep: out += " " + old_lines[edit.line] + "\n"; break;
        case Edit::Kind::Delete:
          out += "-" + old_lines[edit.line] + "\n";
          break;
        case Edit::Kind::Insert:
          out += "+" + new_lines[edit.line] + "\n";
          break;
      }
    }
    read = last + 1;
  }
  return out;
}

bool reads_stdin(const CliConfig& config) {
  // Standard input is a source only when `--stdin` names it;
  // naming no file means the package in the current directory.
  return config.fmt_stdin;
}

ResultCode run_fmt(const CliConfig& config,
                   pipeline::PipelineContext& ctx,
                   Envelope& envelope) {
  envelope.bag = &ctx.bag;
  envelope.sources = &ctx.sources;
  const alcy_fmt::FormatConfig layout = alcy_fmt::default_format_config();
  const bool check_only = config.fmt_check;

  if (reads_stdin(config)) {
    base::Result<std::string, std::string_view> text = read_stdin();
    if (text.is_err()) {
      ctx.bag.emit_message(diag::Severity::Error,
                           i18n::format<i18n::Key::CliFmtReadFailed>(
                               config.language, STDIN_NAME));
      return ResultCode::FmtFailed;
    }
    const std::string source = std::move(text).unwrap();
    const std::string formatted = alcy_fmt::format(source, layout);
    envelope.file_count = 1;
    if (check_only || config.fmt_diff) {
      if (formatted != source) {
        if (config.fmt_diff) {
          print_diff(std::string(STDIN_NAME), source, formatted);
        } else {
          ctx.bag.emit_message(diag::Severity::Error,
                               i18n::format<i18n::Key::CliFmtNotFormatted>(
                                   config.language, STDIN_NAME));
        }
        envelope.receipt_kind = ReceiptKind::Fmt;
        envelope.units_run = 1;
        envelope.failed_units = {std::string(STDIN_NAME)};
        return ResultCode::FmtNotClean;
      }
      envelope.status = Status::Ok;
      envelope.outcome = Outcome::Formatted;
      envelope.receipt_kind = ReceiptKind::Fmt;
      envelope.units_run = 1;
      return ResultCode::Success;
    }
    io::write(io::STDOUT_FD, formatted.data(), formatted.size());
    envelope.status = Status::Ok;
    envelope.outcome = Outcome::Piped;
    return ResultCode::Success;
  }

  // Build target list. Every positional is queried against the
  // filesystem: a file joins the plan as itself, a directory joins the
  // files its project declares, and a path that names neither is the
  // refusal a reader can act on.
  bool failed = false;
  std::vector<std::string> failed_names;
  std::vector<std::string> dirs;
  std::vector<std::string> files;
  for (std::string_view named : config.fmt_files) {
    std::string path(named);
    if (io::is_file(path)) {
      if (excluded(path, config.fmt_exclude)) {
        continue;
      }
      files.emplace_back(path);
      continue;
    }
    if (io::is_dir(path)) {
      dirs.push_back(std::move(path));
      continue;
    }
    const std::string message =
        i18n::format<i18n::Key::PipelineNoSuchFile>(config.language, path);
    ctx.bag.emit_message(diag::Severity::Error, message);
    failed = true;
    failed_names.push_back(std::move(path));
  }
  if (failed) {
    // A positional that named nothing is the run's refusal: reporting it
    // and continuing would turn the typo into a quiet success.
    return ResultCode::FmtFailed;
  }
  {
    std::vector<std::string> discovered_dirs = dirs;
    if (config.fmt_files.empty()) {
      // No positionals: the working directory's project is what the run
      // formats.
      discovered_dirs.emplace_back(config.input.empty() ? "." : config.input);
    }
    for (const std::string& dir : discovered_dirs) {
      base::Result<path::Path, diag::Reported> acted =
          pipeline::manifest_directory(ctx, dir);
      if (acted.is_err()) {
        return ResultCode::FmtFailed;
      }
      const std::string raw_input(std::move(acted).unwrap().as_view());
      base::Result<pipeline::ManifestProbe, diag::Reported> probe =
          pipeline::require_package_manifest(ctx, raw_input, true);
      if (probe.is_err()) {
        return ResultCode::FmtFailed;
      }
      pipeline::ManifestProbe found = std::move(probe).unwrap();
      const std::optional<std::string_view> manifest_bytes =
          ctx.sources.bytes(found.manifest);
      const bool project = manifest_bytes.has_value() &&
                           pkg::probe_manifest_kind(*manifest_bytes) ==
                               pkg::ManifestKind::Project;
      if (project) {
        base::Result<pkg::ProjectManifest, diag::Reported> parsed =
            pkg::parse_project_manifest(*manifest_bytes, found.manifest_name,
                                        found.manifest, ctx.bag, ctx.arena);
        if (parsed.is_err()) {
          return ResultCode::FmtFailed;
        }
        pkg::ProjectManifest project_manifest = std::move(parsed).unwrap();
        base::Result<void, pkg::ProjectError> verified =
            pkg::verify_project_manifest(project_manifest);
        if (verified.is_err()) {
          pkg::report_project_error(std::move(verified).unwrap_err(),
                                    found.manifest_name, ctx.bag);
          return ResultCode::FmtFailed;
        }
        if (project_manifest.package_count == 0) {
          return ResultCode::Success;
        }
        for (u32 i = 0; i < project_manifest.package_count; ++i) {
          base::Result<pipeline::ManifestProbe, diag::Reported> member_probe =
              pipeline::require_package_manifest(
                  ctx, found.root.join(project_manifest.packages[i]).as_view(),
                  false);
          if (member_probe.is_err()) {
            return ResultCode::FmtFailed;
          }
          pipeline::ManifestProbe member = std::move(member_probe).unwrap();
          base::Result<std::vector<std::string>, diag::Reported> collected =
              collect_package_files(ctx, member.root.as_view(),
                                    config.fmt_exclude);
          if (collected.is_err()) {
            return ResultCode::FmtFailed;
          }
          for (const std::string& f : std::move(collected).unwrap()) {
            files.push_back(f);
          }
        }
      } else {
        base::Result<std::vector<std::string>, diag::Reported> collected =
            collect_package_files(ctx, found.root.as_view(),
                                  config.fmt_exclude);
        if (collected.is_err()) {
          return ResultCode::FmtFailed;
        }
        files = std::move(collected).unwrap();
      }
    }
  }

  // dedup
  {
    std::set<std::string> seen;
    std::vector<std::string> unique;
    for (const std::string& f : files) {
      if (seen.insert(f).second) {
        unique.push_back(f);
      }
    }
    files = std::move(unique);
  }

  if (files.empty()) {
    envelope.file_count = 0;
    envelope.status = Status::Ok;
    envelope.outcome = Outcome::Formatted;
    envelope.receipt_kind = ReceiptKind::Fmt;
    return ResultCode::Success;
  }

  // A stream carries one file's layout, so a target that names or
  // discovers more than one is refused rather than written in place:
  // --stdout asked for the result on standard output.
  if (config.fmt_stdout && files.size() != 1) {
    ctx.bag.emit_message(
        diag::Severity::Error,
        i18n::format<i18n::Key::CliFmtStdoutTakesOneFile>(config.language));
    return ResultCode::ArgParseError;
  }

  bool piped = false;
  usize unclean = 0;
  for (const std::string& named : files) {
    if (!io::is_file(named)) {
      // An absent file is a different refusal from one that cannot be
      // read: the name says which, so the writer can spell it right.
      const std::string message =
          io::is_dir(named) ? i18n::format<i18n::Key::PipelineNotADirectory>(
                                  config.language, named)
                            : i18n::format<i18n::Key::PipelineNoSuchFile>(
                                  config.language, named);
      ctx.bag.emit_message(diag::Severity::Error, message);
      failed = true;
      failed_names.push_back(named);
      continue;
    }
    std::string source;
    if (!io::try_read_file(named, source)) {
      // The name passed the regular-file check, so this is a file whose
      // bytes would not arrive: reporting it beats formatting nothing
      // and calling the run clean.
      ctx.bag.emit_message(
          diag::Severity::Error,
          i18n::format<i18n::Key::CliFmtReadFailed>(config.language, named));
      failed = true;
      failed_names.push_back(named);
      continue;
    }
    const std::string formatted = alcy_fmt::format(source, layout);
    if (check_only || config.fmt_diff) {
      if (formatted == source) {
        continue;
      }
      if (config.fmt_diff) {
        print_diff(named, source, formatted);
      } else {
        ctx.bag.emit_message(diag::Severity::Error,
                             i18n::format<i18n::Key::CliFmtNotFormatted>(
                                 config.language, named));
      }
      ++unclean;
      failed_names.push_back(named);
      continue;
    }
    // A layout that matches its source still leaves through the stream:
    // a reader of the pipe asked for the file's text, not for a change.
    if (config.fmt_stdout) {
      io::write(io::STDOUT_FD, formatted.data(), formatted.size());
      piped = true;
      continue;
    }
    if (formatted == source) {
      continue;
    }
    const std::span<const u8> bytes{
        reinterpret_cast<const u8*>(formatted.data()), formatted.size()};
    if (!io::write_file(bytes, named)) {
      ctx.bag.emit_message(
          diag::Severity::Error,
          i18n::format<i18n::Key::CliFmtWriteFailed>(config.language, named));
      failed = true;
      failed_names.push_back(named);
    }
  }
  envelope.file_count = files.size();
  if (failed || unclean > 0) {
    envelope.receipt_kind = ReceiptKind::Fmt;
    envelope.units_run = files.size();
    envelope.failed_units = std::move(failed_names);
    if (failed) {
      return ResultCode::FmtFailed;
    }
    return ResultCode::FmtNotClean;
  }
  envelope.status = Status::Ok;
  if (piped) {
    envelope.outcome = Outcome::Piped;
  } else {
    envelope.outcome = Outcome::Formatted;
    envelope.receipt_kind = ReceiptKind::Fmt;
    envelope.units_run = files.size();
  }
  return ResultCode::Success;
}

}  // namespace cli
