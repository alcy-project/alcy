// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "lsp/manifest.h"

#include <array>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diag/bag.h"
#include "diag/diagnostic.h"
#include "diag/span.h"
#include "diag/stage.h"
#include "fpag/io/io_util.h"
#include "fpag/mem/arena.h"
#include "i18n/language.h"
#include "linter/config.h"
#include "linter/rule.h"
#include "lsp/diagnostics.h"
#include "lsp/document.h"
#include "lsp/protocol.h"
#include "lsp/workspace.h"
#include "path/path.h"
#include "pipeline/diag_code.h"
#include "pipeline/modules.h"
#include "pipeline/pipeline.h"
#include "pipeline/pipeline_context.h"
#include "pkg/manifest.h"
#include "pkg/profile.h"
#include "pkg/toolchain.h"
#include "source/source.h"
#include "target/target.h"
#include "text/json.h"

namespace lsp {

namespace {

using tok = std::string_view;

// Which manifest parser a document asks for. A package and a project
// share the `alcy.toml` spelling; the parse probes the bytes.
enum class ManifestFile : u8 {
  Manifest,
  Toolchain,
  Profile,
  Lint,
  Other,
};

tok basename_of(std::string_view uri) {
  const usize slash = uri.find_last_of('/');
  return slash == std::string_view::npos ? uri : uri.substr(slash + 1);
}

ManifestFile manifest_file(std::string_view uri) {
  if (basename_of(uri) == "alcy.toml") {
    return ManifestFile::Manifest;
  }
  if (uri.find(".toml") == std::string_view::npos) {
    return ManifestFile::Other;
  }
  const usize config = uri.rfind("/.alcy/");
  if (config == std::string_view::npos) {
    return ManifestFile::Other;
  }
  const tok rest = uri.substr(config + 7);
  if (rest == "toolchain.toml") {
    return ManifestFile::Toolchain;
  }
  if (rest == "profile.toml") {
    return ManifestFile::Profile;
  }
  if (rest == "lint.toml") {
    return ManifestFile::Lint;
  }
  return ManifestFile::Other;
}

// One key a manifest table accepts, with the sentence an editor shows
// beside it. The sentences say what the parsers enforce; a key the
// parser refuses has no entry here.
struct KeyDoc {
  tok name;
  tok doc;
};

struct TableDoc {
  // The dotted path the document spells, without quotes. Empty names
  // the document's top level.
  tok path;
  tok doc;
  std::span<const KeyDoc> keys;
};

constexpr std::array<KeyDoc, 6> PACKAGE_KEYS{{
    {"name", "the package's name; the identity other manifests address"},
    {"version", "strict `X.Y.Z`; `version.project = true` takes the project's"},
    {"owner", "the owner; empty is a local, unowned package"},
    {"license", "the license expression; empty grants nothing"},
    {"edition", "the language edition the package is written against"},
    {"targets", "the triples the package declares support for"},
}};

constexpr std::array<KeyDoc, 2> TARGET_KEYS{{
    {"path", "the entry file the target builds, relative to the package root"},
    {"name", "the binary the target emits; empty takes the package's name"},
}};

constexpr std::array<KeyDoc, 2> MODULE_KEYS{{
    {"include",
     "module paths relative to the package root; `\"*\"` takes every "
     "discovered source"},
    {"export", "the public surface of a library package"},
}};

constexpr std::array<KeyDoc, 7> DEPENDENCY_KEYS{{
    {"path", "a local directory the dependency loads from"},
    {"version",
     "a requirement: `1.2.x`, `1.x`, comparisons, or a comma conjunction"},
    {"git", "the repository a git dependency clones"},
    {"branch", "the git branch to track; one of branch, tag, rev"},
    {"tag", "the git tag to track; one of branch, tag, rev"},
    {"rev", "the git revision to track; one of branch, tag, rev"},
    {"registry", "the registry the dependency comes from"},
}};

constexpr std::array<KeyDoc, 2> SPEC_KEYS{{
    {"project-only", "specs this package seals to its project"},
    {"implement", "specs another package's seal lets this one implement"},
}};

constexpr std::array<KeyDoc, 5> SUITE_KEYS{{
    {"name",
     "the project's name; members are addressed as `<owner>/<project>`"},
    {"owner", "the project's owner"},
    {"version",
     "the project's version; `version.project = true` in a member takes it"},
    {"license",
     "the project's license; `license.project = true` in a member takes it"},
    {"packages", "the member paths, relative to the project root"},
}};

constexpr std::array<KeyDoc, 3> TOOLCHAIN_KEYS{{
    {"freestanding", "link without a C runtime; the compiler emits `_start`"},
    {"linker",
     "the system driver the link step hands the binary to; empty takes the "
     "default"},
    {"link-args", "the arguments the driver is given"},
}};

constexpr std::array<KeyDoc, 4> PROFILE_KEYS{{
    {"optimize", "whether the optimizer runs"},
    {"on-panic",
     "what a panic does before it ends the program: `abort` or `backtrace`"},
    {"overflow-checks", "whether arithmetic overflow ends the program"},
    {"opt",
     "per-feature optimizer overrides; the keys are the optimizer's feature "
     "names"},
}};

constexpr std::array<KeyDoc, 4> LINT_KEYS{{
    {"level", "the level every rule starts from: `allow`, `warn`, or `deny`"},
    {"borrow-checks",
     "whether the lint run walks the borrow checker's findings"},
    {"deny-warnings", "whether a warning fails the run"},
    {"rules", "per-rule settings, keyed by the rule's id"},
}};

constexpr std::array<TableDoc, 7> PACKAGE_TABLES{{
    {"",
     "the manifest's top level; a package declares [package] and [modules]",
     {}},
    {"package", "the package's identity", PACKAGE_KEYS},
    {"lib", "the library target: the root module the package's sources name",
     TARGET_KEYS},
    {"bin", "a declared binary target", TARGET_KEYS},
    {"modules",
     "which sources are modules, and which names the package exports",
     MODULE_KEYS},
    // The trailing dot is the rule a dependency entry's keys answer at:
    // the keys below [dependencies] are the entry's, and [dependencies]
    // itself names packages, which are freeform.
    {"dependencies.",
     "where every dependency comes from and what versions satisfy it",
     DEPENDENCY_KEYS},
    {"spec", "the specs this package seals to its project or implements",
     SPEC_KEYS},
}};

constexpr std::array<TableDoc, 2> SUITE_TABLES{{
    {"", "the manifest's top level; a project declares [project]", {}},
    {"project", "the project's identity and its member paths", SUITE_KEYS},
}};

constexpr std::array<TableDoc, 2> TOOLCHAIN_TABLES{{
    {"", "the goal package's link configuration; every key is top level",
     TOOLCHAIN_KEYS},
}};

constexpr std::array<TableDoc, 2> PROFILE_TABLES{{
    {"",
     "one table per named profile; `debug` and `release` override the "
     "built-ins",
     PROFILE_KEYS},
}};

constexpr std::array<TableDoc, 3> LINT_TABLES{{
    {"", "the lint run's configuration; every key but [rules] is top level",
     LINT_KEYS},
    {"rules", "per-rule settings, keyed by the rule's id", {}},
}};

// The tables one manifest file's editor answers read.
std::span<const TableDoc> tables_for(ManifestFile kind) {
  switch (kind) {
    case ManifestFile::Manifest: return PACKAGE_TABLES;
    case ManifestFile::Toolchain: return TOOLCHAIN_TABLES;
    case ManifestFile::Profile: return PROFILE_TABLES;
    case ManifestFile::Lint: return LINT_TABLES;
    case ManifestFile::Other: return {};
  }
  return {};
}

// A package and a project share the `alcy.toml` name; the bytes say
// which key surface the editor reads.
std::span<const TableDoc> tables_for_document(const Document& document,
                                              ManifestFile kind) {
  if (kind == ManifestFile::Manifest &&
      pkg::probe_manifest_kind(document.text()) == pkg::ManifestKind::Project) {
    return SUITE_TABLES;
  }
  return tables_for(kind);
}

// The key lists a table at `path` accepts. A path that ends in a dot
// answers for every table below it, not for the table itself: the keys
// below [dependencies] are a dependency entry's, and [dependencies]
// itself names packages, which are freeform.
std::span<const KeyDoc> keys_for(std::span<const TableDoc> tables,
                                 tok table_path) {
  for (const TableDoc& table : tables) {
    if (table.path.empty()) {
      continue;
    }
    if (table.path.ends_with('.')) {
      if (table_path.starts_with(table.path)) {
        return table.keys;
      }
      continue;
    }
    if (table_path == table.path) {
      return table.keys;
    }
  }
  return {};
}

// The sentence a table's own header carries.
tok table_doc(std::span<const TableDoc> tables, tok table_path) {
  for (const TableDoc& table : tables) {
    if (table.path == table_path) {
      return table.doc;
    }
  }
  return {};
}

tok trim(tok value) {
  while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
    value.remove_prefix(1);
  }
  while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) {
    value.remove_suffix(1);
  }
  return value;
}

tok key_on_line(tok line) {
  const usize equals = line.find('=');
  if (equals == tok::npos) {
    return {};
  }
  return trim(line.substr(0, equals));
}

// Where the cursor sits in the document's key surface. The scan is
// line-based on purpose: a buffer mid-edit rarely parses, and the
// answer a completion needs is which table the cursor is in and what
// shape of token it would extend.
struct Cursor {
  // The dotted table path the innermost header above the cursor names,
  // without quotes; empty at the top level.
  std::string table;
  // The partial token the cursor would extend.
  tok prefix;
  // The cursor extends a `[` header it has not closed.
  bool table_name = false;
  // The cursor sits on a key position, before the line's `=`.
  bool key = false;
  // The cursor sits after a key's `=`, where a value would go.
  bool value = false;
  // The key whose value the cursor would complete.
  tok value_key;
  // The value opened a quote the completion completes inside.
  bool quoted = false;
};

// The table path the lines above `line_start` last named.
std::string table_above(tok text, usize line_start) {
  std::string table;
  usize start = 0;
  while (start < line_start) {
    const usize end = text.find('\n', start);
    const usize stop = end == tok::npos ? text.size() : end;
    const tok body = trim(text.substr(start, stop - start));
    if (body.starts_with('[') && body.ends_with(']')) {
      table.clear();
      for (const char c : body.substr(1, body.size() - 2)) {
        if (c != '"') {
          table.push_back(c);
        }
      }
    }
    if (end == tok::npos) {
      break;
    }
    start = end + 1;
  }
  return table;
}

Cursor cursor_context(tok text, usize offset) {
  Cursor cursor;
  usize line_start = 0;
  while (true) {
    usize line_end = text.find('\n', line_start);
    if (line_end == tok::npos) {
      line_end = text.size();
    }
    if (offset >= line_start && offset <= line_end) {
      const tok head = trim(text.substr(line_start, offset - line_start));
      // A line that opens with an unclosed `[` is a table header being
      // typed. A `[` later in the line is a value's array.
      if (head.starts_with('[') && head.find(']') == tok::npos) {
        cursor.table_name = true;
        cursor.prefix = trim(head.substr(1));
        return cursor;
      }
      const usize equals = head.find('=');
      if (equals != tok::npos) {
        cursor.value = true;
        cursor.value_key =
            key_on_line(text.substr(line_start, line_end - line_start));
        tok value = trim(head.substr(equals + 1));
        if (!value.empty() && value.front() == '"') {
          cursor.quoted = true;
          value.remove_prefix(1);
        }
        cursor.prefix = value;
        return cursor;
      }
      usize start = head.size();
      while (start > 0) {
        const char c = head[start - 1];
        const bool word = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                          (c >= '0' && c <= '9') || c == '_' || c == '-' ||
                          c == '"' || c == '.';
        if (!word) {
          break;
        }
        --start;
      }
      cursor.key = true;
      cursor.prefix = head.substr(start);
      return cursor;
    }
    if (line_end == text.size()) {
      break;
    }
    line_start = line_end + 1;
  }
  cursor.table = table_above(text, text.size());
  return cursor;
}

// The labels a completion offers, before the prefix narrows them.
struct Candidate {
  tok label;
  tok detail;
  CompletionItemKind kind = CompletionItemKind::Property;
};

// The values one enumerable key accepts, when it accepts any. A value
// a manifest spells as a string completes with the quotes; a boolean
// completes bare.
std::optional<std::vector<Candidate>> value_candidates(ManifestFile kind,
                                                       tok table,
                                                       tok key) {
  std::vector<Candidate> out;
  if (key == "on-panic") {
    out.push_back(Candidate{"abort", "", CompletionItemKind::Value});
    out.push_back(Candidate{"backtrace", "", CompletionItemKind::Value});
    return out;
  }
  if (key == "optimize" || key == "overflow-checks" || key == "freestanding" ||
      key == "borrow-checks" || key == "deny-warnings") {
    out.push_back(Candidate{"true", "", CompletionItemKind::Value});
    out.push_back(Candidate{"false", "", CompletionItemKind::Value});
    return out;
  }
  if (kind == ManifestFile::Manifest && table == "package" &&
      key == "targets") {
    for (const target::Descriptor& descriptor : target::KNOWN_TARGETS) {
      out.push_back(
          Candidate{descriptor.triple, "", CompletionItemKind::Value});
    }
    return out;
  }
  return std::nullopt;
}

bool starts_with(tok value, tok prefix) {
  return value.size() >= prefix.size() &&
         value.compare(0, prefix.size(), prefix) == 0;
}

// Registers an open buffer's file for every include entry the disk does
// not answer. The selection is a question about the package the editor
// is moving toward: a module whose file is open but not yet written is
// counted, not reported missing.
std::vector<source::FileId> overlay_open_includes(
    const pkg::PackageManifest& manifest,
    const path::Path& root,
    const DocumentStore& documents,
    source::SourceManager& sources) {
  std::vector<source::FileId> overlaid;
  for (u32 i = 0; i < manifest.modules.include_count; ++i) {
    const tok entry = manifest.modules.include[i];
    if (entry == "*") {
      continue;
    }
    const std::string candidate(
        root.join(std::string(entry) + std::string(path::SOURCE_EXTENSION))
            .as_view());
    // The disk answers first: a file that loads needs no overlay, and
    // one that is absent is the case the overlay exists for.
    base::Result<source::FileId, source::SourceError> on_disk =
        sources.load(candidate);
    if (on_disk.is_ok() ||
        std::move(on_disk).unwrap_err() != source::SourceError::NotFound) {
      continue;
    }
    const std::string uri = workspace::path_to_uri(candidate);
    const Document* buffer = documents.find(uri);
    if (buffer == nullptr) {
      continue;
    }
    overlaid.push_back(sources.add_virtual(candidate, buffer->text()));
  }
  return overlaid;
}

// The diagnostics a manifest parse and its selection reported, in the
// shape a publish carries. A finding whose subject is the manifest is
// placed on the range it names; the shape above says how a finding
// about another document is treated.
text::JsonValue manifest_bag_to_diagnostics(const Document& document,
                                            const diag::DiagBag& bag,
                                            source::FileId file) {
  text::JsonValue array = text::JsonValue::make_array();
  for (u32 i = 0; i < bag.size(); ++i) {
    const diag::Diagnostic* diagnostic = bag.at(i);
    if (diagnostic == nullptr) {
      continue;
    }
    const std::optional<diag::Span> primary = diagnostic->primary_text_span();
    // A finding about a source file - a file nothing selected - is the
    // manifest reader's to fix, so it is adopted here as a file-level
    // warning. Every other finding about another document is dropped,
    // and a structural verdict with no span sits at the file start: the
    // whole manifest is its subject.
    bool adopted = false;
    if (primary.has_value() && primary->file != file) {
      adopted =
          diagnostic->code.has_value() &&
          *diagnostic->code ==
              diag::Code{diag::Stage::Pipeline,
                         static_cast<u8>(pipeline::DiagCode::UnselectedFile)};
      if (!adopted) {
        continue;
      }
    }
    const u32 offset = primary.has_value() ? primary->offset : 0;
    const u32 length = primary.has_value() && !adopted ? primary->length : 0;
    text::JsonValue entry = text::JsonValue::make_object();
    entry.set("range", range_json(document, offset, length));
    f64 severity = 1.0;
    if (diagnostic->severity == diag::Severity::Warning) {
      severity = 2.0;
    } else if (diagnostic->severity == diag::Severity::Note) {
      severity = 3.0;
    }
    entry.set("severity", text::JsonValue::make_number(severity));
    entry.set("source", text::JsonValue::make_string("alcy"));
    if (diagnostic->code.has_value()) {
      entry.set("code", text::JsonValue::make_string(diagnostic_code_string(
                            diagnostic->severity, *diagnostic->code)));
    }
    entry.set("message",
              text::JsonValue::make_string(std::string(diagnostic->message)));
    array.push(std::move(entry));
  }
  return array;
}

}  // namespace

bool manifest_document(std::string_view uri) {
  return manifest_file(uri) != ManifestFile::Other;
}

text::JsonValue manifest_diagnostics(const Document& document,
                                     const DocumentStore& documents) {
  const ManifestFile kind = manifest_file(document.uri());
  const tok bytes = document.text();
  // The parse and the selection share one context: the selection reads
  // the manifest the parse produced, and both report through one bag.
  pipeline::PipelineContext context{i18n::Language::EnUs, 1u << 20};
  diag::DiagBag& bag = context.bag;
  mem::Arena& arena = context.arena;
  source::SourceManager& sources = context.sources;
  const source::FileId file = sources.add_virtual(document.uri(), bytes);
  const tok name = basename_of(document.uri());
  switch (kind) {
    case ManifestFile::Manifest: {
      if (pkg::probe_manifest_kind(bytes) == pkg::ManifestKind::Project) {
        base::Result<pkg::ProjectManifest, diag::Reported> parsed =
            pkg::parse_project_manifest(bytes, name, file, bag, arena);
        if (parsed.is_ok()) {
          const pkg::ProjectManifest& manifest = std::move(parsed).unwrap();
          base::Result<void, pkg::ProjectError> verified =
              pkg::verify_project_manifest(manifest);
          if (verified.is_err()) {
            pkg::report_project_error(std::move(verified).unwrap_err(),
                                      manifest.name, bag);
          }
        }
        break;
      }
      base::Result<pkg::PackageManifest, diag::Reported> parsed =
          pkg::parse_manifest(bytes, name, file, bag, arena);
      if (parsed.is_err()) {
        break;
      }
      const pkg::PackageManifest& manifest = std::move(parsed).unwrap();
      base::Result<void, pkg::ManifestError> verified =
          pkg::verify_manifest(manifest);
      if (verified.is_err()) {
        pkg::report_manifest_error(std::move(verified).unwrap_err(),
                                   manifest.name, bag);
        break;
      }
      // The selection the compiler runs over every build: the manifest
      // from this buffer, the files from the disk under it. An entry
      // whose file exists only as an open buffer counts too - the
      // overlay registers it before the walk, and the walk's own load
      // then answers with the buffer's registration.
      const std::optional<std::string> manifest_path =
          workspace::uri_to_path(document.uri());
      // The selection reconciles the manifest with the package's own
      // directory, so it answers only when that directory exists: an
      // unsaved manifest has no disk to reconcile with yet.
      const path::Path root = [&] {
        if (!manifest_path.has_value()) {
          return path::Path::from_native(".").unwrap();
        }
        return path::Path::from_native(*manifest_path).unwrap().parent();
      }();
      if (manifest_path.has_value() &&
          io::is_dir(std::string(root.as_view()))) {
        const std::vector<source::FileId> overlaid =
            overlay_open_includes(manifest, root, documents, sources);
        base::Result<pipeline::DiscoveredSources, diag::Reported> discovered =
            pipeline::discover_sources(root.as_view(), sources, bag);
        if (discovered.is_ok()) {
          pipeline::DiscoveredSources found = std::move(discovered).unwrap();
          found.files.insert(found.files.end(), overlaid.begin(),
                             overlaid.end());
          (void)pipeline::select_modules(context, manifest, root, found.files);
        }
      }
      break;
    }
    case ManifestFile::Toolchain:
      (void)pkg::parse_toolchain(bytes, name, file, bag, arena);
      break;
    case ManifestFile::Profile:
      (void)pkg::parse_profile(bytes, name, file, bag, arena);
      break;
    case ManifestFile::Lint:
      (void)linter::parse_lint_config(bytes, name, file, bag, arena);
      break;
    case ManifestFile::Other: break;
  }
  return manifest_bag_to_diagnostics(document, bag, file);
}

text::JsonValue manifest_completion(const Document& document,
                                    Position position) {
  const ManifestFile kind = manifest_file(document.uri());
  const tok text = document.text();
  const usize offset = document.index().byte_offset(text, position);
  Cursor cursor = cursor_context(text, offset);
  if (cursor.table.empty()) {
    cursor.table = table_above(text, offset);
  }
  std::vector<Candidate> candidates;
  const std::span<const TableDoc> tables = tables_for_document(document, kind);
  if (cursor.table_name) {
    for (const TableDoc& table : tables) {
      if (!table.path.empty()) {
        tok label = table.path;
        if (label.ends_with('.')) {
          label.remove_suffix(1);
        }
        candidates.push_back(
            Candidate{label, table.doc, CompletionItemKind::Module});
      }
    }
  } else if (cursor.value) {
    std::optional<std::vector<Candidate>> values =
        value_candidates(kind, cursor.table, cursor.value_key);
    if (values.has_value()) {
      candidates = std::move(*values);
    }
  } else if (cursor.key) {
    if (kind == ManifestFile::Lint && cursor.table == "rules") {
      for (const linter::Rule& rule : linter::all_rules()) {
        candidates.push_back(
            Candidate{rule.id, rule.summary, CompletionItemKind::Property});
      }
    } else if (cursor.table.empty()) {
      // The top level takes whole tables; a bare key there is not a
      // thing the manifest reads.
      for (const TableDoc& table : tables) {
        if (!table.path.empty()) {
          tok label = table.path;
          if (label.ends_with('.')) {
            label.remove_suffix(1);
          }
          candidates.push_back(
              Candidate{label, table.doc, CompletionItemKind::Module});
        }
      }
    } else {
      for (const KeyDoc& key : keys_for(tables, cursor.table)) {
        candidates.push_back(
            Candidate{key.name, key.doc, CompletionItemKind::Property});
      }
    }
  }

  // A string value's quotes belong to the document: the completion
  // closes them when the value opened one, wraps the insert when it
  // did not.
  text::JsonValue array = text::JsonValue::make_array();
  const usize prefix_start = offset - cursor.prefix.size();
  for (const Candidate& candidate : candidates) {
    if (!starts_with(candidate.label, cursor.prefix)) {
      continue;
    }
    std::string inserted(candidate.label);
    if (candidate.kind == CompletionItemKind::Value &&
        candidate.label != "true" && candidate.label != "false") {
      if (cursor.quoted) {
        inserted.push_back('"');
      } else {
        inserted.insert(0, 1, '"');
        inserted.push_back('"');
      }
    }
    text::JsonValue item = text::JsonValue::make_object();
    item.set("label",
             text::JsonValue::make_string(std::string(candidate.label)));
    item.set("kind",
             text::JsonValue::make_number(static_cast<f64>(candidate.kind)));
    if (!candidate.detail.empty()) {
      item.set("detail",
               text::JsonValue::make_string(std::string(candidate.detail)));
    }
    text::JsonValue range = range_json(document, static_cast<u32>(prefix_start),
                                       static_cast<u32>(cursor.prefix.size()));
    text::JsonValue edit = text::JsonValue::make_object();
    edit.set("range", std::move(range));
    edit.set("newText", text::JsonValue::make_string(inserted));
    item.set("textEdit", std::move(edit));
    array.push(std::move(item));
  }
  text::JsonValue list = text::JsonValue::make_object();
  list.set("isIncomplete", text::JsonValue::make_bool(false));
  list.set("items", std::move(array));
  return list;
}

std::optional<std::string> manifest_hover(const Document& document,
                                          Position position) {
  const ManifestFile kind = manifest_file(document.uri());
  const std::span<const TableDoc> tables = tables_for_document(document, kind);
  if (tables.empty()) {
    return std::nullopt;
  }
  const tok text = document.text();
  const usize offset = document.index().byte_offset(text, position);
  usize line_start = 0;
  while (true) {
    usize line_end = text.find('\n', line_start);
    if (line_end == tok::npos) {
      line_end = text.size();
    }
    if (offset >= line_start && offset <= line_end) {
      const tok line = trim(text.substr(line_start, line_end - line_start));
      if (line.starts_with('[')) {
        // The header the cursor sits on: its sentence, with the path
        // the document spelled.
        std::string stripped;
        for (const char c : line.substr(1, line.size() - 2)) {
          if (c != '"') {
            stripped.push_back(c);
          }
        }
        const tok doc = table_doc(tables, stripped);
        if (doc.empty()) {
          return std::nullopt;
        }
        return "### `[" + stripped + "]`\n\n" + std::string(doc);
      }
      const usize equals = line.find('=');
      if (equals == tok::npos) {
        return std::nullopt;
      }
      const tok key = trim(line.substr(0, equals));
      const std::string table = table_above(text, line_start);
      for (const KeyDoc& known : keys_for(tables, table)) {
        if (known.name == key) {
          return "### `" + std::string(key) + "`\n\n" + std::string(known.doc);
        }
      }
      return std::nullopt;
    }
    if (line_end == text.size()) {
      break;
    }
    line_start = line_end + 1;
  }
  return std::nullopt;
}

}  // namespace lsp
