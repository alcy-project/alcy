// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "diag/json.h"

#include <iterator>
#include <optional>
#include <string>
#include <string_view>

#include "diag/bag.h"
#include "diag/diagnostic.h"
#include "diag/origin.h"
#include "diag/render.h"
#include "diag/span.h"
#include "diag/stage.h"
#include "fmt/format.h"
#include "i18n/language.h"
#include "i18n/messages.h"
#include "source/source.h"
#include "text/json.h"

namespace diag {
namespace {

const char* severity_name(Severity severity) {
  switch (severity) {
    case Severity::Note: return "note";
    case Severity::Warning: return "warning";
    case Severity::Error: return "error";
  }
  return "error";
}

const char* stage_name(Stage stage) {
  switch (stage) {
    case Stage::Lexer: return "lexer";
    case Stage::Parser: return "parser";
    case Stage::Analyzer: return "analyzer";
    case Stage::Lowering: return "lowering";
    case Stage::Borrow: return "borrow";
    case Stage::Ir: return "ir";
    case Stage::Pkg: return "pkg";
    case Stage::Pipeline: return "pipeline";
    case Stage::CodegenLlvm: return "codegen_llvm";
    case Stage::CodegenNative: return "codegen";
    case Stage::Lint: return "lint";
  }
  return "lexer";
}

void append_string(std::string& out, std::string_view value) {
  text::append_json_string(out, value);
}

void append_nullable_string(std::string& out, std::string_view value) {
  if (value.empty()) {
    out += "null";
  } else {
    append_string(out, value);
  }
}

void append_bool(std::string& out, bool value) {
  out += value ? "true" : "false";
}

struct FileInfo {
  std::optional<std::string> name;
  std::optional<std::string_view> bytes;
};

FileInfo file_info(source::FileId file,
                   const source::SourceManager* sources,
                   const RenderOptions& options) {
  if (sources == nullptr) {
    return {};
  }
  const std::optional<std::string_view> name = sources->name(file);
  const std::optional<std::string_view> bytes = sources->bytes(file);
  if (!name.has_value() || !bytes.has_value()) {
    return {};
  }
  return FileInfo{display_path(*name, sources->is_mapped(file), options),
                  *bytes};
}

void append_file(std::string& out, const FileInfo& info) {
  if (!info.name.has_value()) {
    out += "null";
  } else {
    append_string(out, *info.name);
  }
}

void append_position(std::string& out,
                     source::FileId file,
                     const FileInfo& info,
                     u32 offset,
                     LineIndex& lines) {
  if (!info.bytes.has_value() || offset > info.bytes->size()) {
    out += "null";
    return;
  }
  const SourceLine position = lines.line_at(file, *info.bytes, offset);
  out += R"({"line":)";
  text::append_json_number(out, position.number);
  out += R"(,"column":)";
  text::append_json_number(out, position.column);
  out += '}';
}

void append_range(std::string& out,
                  source::FileId file,
                  Span span,
                  const FileInfo& info,
                  LineIndex& lines) {
  out += R"({"byte_offset":)";
  text::append_json_number(out, span.offset);
  out += R"(,"byte_length":)";
  text::append_json_number(out, span.length);
  out += R"(,"start":)";
  append_position(out, file, info, span.offset, lines);
  out += R"(,"end":)";
  const u64 requested_end = static_cast<u64>(span.offset) + span.length;
  if (!info.bytes.has_value() || requested_end > info.bytes->size()) {
    out += "null";
  } else {
    append_position(out, file, info, static_cast<u32>(requested_end), lines);
  }
  out += '}';
}

const char* operation_name(PathOperation operation) {
  switch (operation) {
    case PathOperation::None: return nullptr;
    case PathOperation::Read: return "read";
    case PathOperation::Write: return "write";
    case PathOperation::CreateDirectory: return "create-directory";
    case PathOperation::Execute: return "execute";
    case PathOperation::Map: return "map";
    case PathOperation::Stat: return "stat";
  }
  return nullptr;
}

const char* error_name(IoErrorKind kind) {
  switch (kind) {
    case IoErrorKind::None: return "none";
    case IoErrorKind::NotFound: return "not_found";
    case IoErrorKind::OpenFailed: return "open_failed";
    case IoErrorKind::MapFailed: return "map_failed";
    case IoErrorKind::NotRegular: return "not_regular";
    case IoErrorKind::ReadFailed: return "read_failed";
    case IoErrorKind::WriteFailed: return "write_failed";
    case IoErrorKind::CreateDirectoryFailed: return "create_directory_failed";
    case IoErrorKind::SpawnFailed: return "spawn_failed";
    case IoErrorKind::WaitFailed: return "wait_failed";
    case IoErrorKind::PermissionDenied: return "permission_denied";
    case IoErrorKind::Other: return "other";
  }
  return "other";
}

const char* configuration_field_name(ConfigurationField field) {
  switch (field) {
    case ConfigurationField::Target: return "target";
    case ConfigurationField::Backend: return "backend";
    case ConfigurationField::OutputKind: return "output-kind";
    case ConfigurationField::Profile: return "profile";
    case ConfigurationField::Linker: return "linker";
    case ConfigurationField::Output: return "output";
  }
  return "target";
}

const char* selection_reason_name(SelectionReason reason) {
  switch (reason) {
    case SelectionReason::Default: return "default";
    case SelectionReason::Fallback: return "fallback";
    case SelectionReason::Inferred: return "inferred";
  }
  return "default";
}

const char* process_status_name(ProcessStatus status) {
  switch (status) {
    case ProcessStatus::Exit: return "exit";
    case ProcessStatus::Signal: return "signal";
    case ProcessStatus::SpawnFailed: return "spawn-failed";
    case ProcessStatus::WaitFailed: return "wait-failed";
  }
  return "spawn-failed";
}

void append_captured(std::string& out, const CapturedOutput& output) {
  out += R"({"prefix":)";
  append_string(out, output.prefix);
  out += R"(,"suffix":)";
  append_string(out, output.suffix);
  out += R"(,"total_bytes":)";
  text::append_json_number(out, output.total_bytes);
  out += R"(,"truncated":)";
  append_bool(out, output.truncated);
  out += '}';
}

void append_origin(std::string& out,
                   const Origin& origin,
                   const source::SourceManager* sources,
                   const RenderOptions& options,
                   LineIndex& lines) {
  out += R"({"kind":)";
  switch (origin.kind) {
    case OriginKind::Text: {
      const TextOrigin& text = origin.storage.text;
      out += R"("text","file":)";
      const FileInfo info = file_info(text.file, sources, options);
      append_file(out, info);
      out += R"(,"range":)";
      if (!text.has_range) {
        out += "null";
      } else {
        append_range(out, text.file, Span{text.file, text.offset, text.length},
                     info, lines);
      }
      out += '}';
      return;
    }
    case OriginKind::Argument: {
      const ArgumentOrigin& argument = origin.storage.argument;
      out += R"("argument","argv_index":)";
      text::append_json_number(out, argument.argv_index);
      out += R"(,"value_index":)";
      if (argument.value_index == NO_ARGUMENT_INDEX) {
        out += "null";
      } else {
        text::append_json_number(out, argument.value_index);
      }
      out += R"(,"name":)";
      if (argument.has_name) {
        append_string(out, argument.name);
      } else {
        out += "null";
      }
      out += R"(,"token":)";
      append_string(out, argument.token);
      out += R"(,"value":)";
      if (argument.has_value) {
        append_string(out, argument.value);
      } else {
        out += "null";
      }
      out += '}';
      return;
    }
    case OriginKind::Path: {
      const PathOrigin& path = origin.storage.path;
      out += R"("path","path":)";
      append_string(out, display_path(path.path, true, options));
      out += R"(,"operation":)";
      const char* operation = operation_name(path.operation);
      if (operation == nullptr) {
        out += "null";
      } else {
        append_string(out, operation);
      }
      out += R"(,"error":)";
      if (path.error.kind == IoErrorKind::None) {
        out += "null";
      } else {
        out += R"({"kind":)";
        append_string(out, error_name(path.error.kind));
        out += R"(,"system_code":)";
        if (path.error.has_system_code) {
          text::append_json_number(out, path.error.system_code);
        } else {
          out += "null";
        }
        out += R"(,"system_message":)";
        append_nullable_string(out, path.error.system_message);
        out += '}';
      }
      out += '}';
      return;
    }
    case OriginKind::Configuration: {
      const ConfigurationOrigin& configuration = origin.storage.configuration;
      out += R"("configuration","field":)";
      append_string(out, configuration_field_name(configuration.field));
      out += R"(,"reason":)";
      append_string(out, selection_reason_name(configuration.reason));
      out += R"(,"value":)";
      append_nullable_string(out,
                             configuration_value(configuration.field, options));
      out += '}';
      return;
    }
    case OriginKind::Process: {
      const ProcessOrigin& process = origin.storage.process;
      out += R"("process","tool":)";
      append_string(out, process.tool);
      out += R"(,"program":)";
      append_string(out, process.program);
      out += R"(,"argv":[)";
      for (u32 i = 0; i < process.argument_count; ++i) {
        if (i != 0) {
          out += ',';
        }
        append_string(out, process.argv[i]);
      }
      out += R"(],"status":{"kind":)";
      append_string(out, process_status_name(process.status));
      out += R"(,"code":)";
      if (process.has_status_code) {
        text::append_json_number(out, process.status_code);
      } else {
        out += "null";
      }
      out += R"(},"output_path":)";
      append_nullable_string(out, process.output_path);
      out += R"(,"stdout":)";
      append_captured(out, process.standard_output);
      out += R"(,"stderr":)";
      append_captured(out, process.standard_error);
      out += '}';
      return;
    }
  }
}

const char* role_name(AnnotationRole role) {
  switch (role) {
    case AnnotationRole::Context: return "context";
    case AnnotationRole::Evaluation: return "evaluation";
    case AnnotationRole::Peer: return "peer";
  }
  return "context";
}

const char* note_kind_name(NoteKind kind) {
  switch (kind) {
    case NoteKind::Note: return "note";
    case NoteKind::Help: return "help";
  }
  return "note";
}

const char* fix_kind_name(FixKind kind) {
  switch (kind) {
    case FixKind::QuickFix: return "quick_fix";
    case FixKind::Refactor: return "refactor";
  }
  return "quick_fix";
}

const char* applicability_name(Applicability applicability) {
  switch (applicability) {
    case Applicability::MachineApplicable: return "machine_applicable";
    case Applicability::MaybeIncorrect: return "maybe_incorrect";
  }
  return "maybe_incorrect";
}

void append_annotation(std::string& out,
                       const Annotation& annotation,
                       bool primary,
                       const source::SourceManager* sources,
                       const RenderOptions& options,
                       LineIndex& lines) {
  if (!primary) {
    out += R"({"role":)";
    append_string(out, role_name(annotation.role));
    out += ',';
  } else {
    out += '{';
  }
  out += R"("origin":)";
  append_origin(out, annotation.origin, sources, options, lines);
  out += R"(,"message":)";
  append_nullable_string(out, annotation.message);
  out += '}';
}

}  // namespace

std::string dropped_diagnostics_note(u32 dropped, i18n::Language language) {
  fmt::memory_buffer text;
  if (dropped == 1) {
    i18n::format_to<i18n::Key::RenderDiagnosticsDroppedSingular>(
        std::back_inserter(text), language, dropped);
  } else {
    i18n::format_to<i18n::Key::RenderDiagnosticsDroppedPlural>(
        std::back_inserter(text), language, dropped);
  }
  return std::string(text.data(), text.size());
}

void append_diagnostic_json(std::string& out,
                            const Diagnostic& diagnostic,
                            const source::SourceManager* sources,
                            const RenderOptions& options,
                            LineIndex* lines) {
  LineIndex local;
  LineIndex& index = lines == nullptr ? local : *lines;
  out += R"({"severity":)";
  append_string(out, severity_name(diagnostic.severity));
  out += R"(,"code":)";
  if (diagnostic.code.has_value()) {
    out += R"({"component":)";
    append_string(out, stage_name(diagnostic.code->stage));
    out += R"(,"id":)";
    text::append_json_number(out, diagnostic.code->id);
    out += '}';
  } else {
    out += "null";
  }
  out += R"(,"check_name":)";
  append_nullable_string(out, diagnostic.check_name);
  out += R"(,"message":)";
  append_string(out, diagnostic.message);
  out += R"(,"primary":)";
  if (diagnostic.has_primary) {
    append_annotation(out, diagnostic.primary, true, sources, options, index);
  } else {
    out += "null";
  }
  out += R"(,"related":[)";
  for (u32 i = 0; i < diagnostic.related_count; ++i) {
    if (i != 0) {
      out += ',';
    }
    append_annotation(out, diagnostic.related[i], false, sources, options,
                      index);
  }
  out += R"(],"notes":[)";
  for (u32 i = 0; i < diagnostic.note_count; ++i) {
    if (i != 0) {
      out += ',';
    }
    out += R"({"kind":)";
    append_string(out, note_kind_name(diagnostic.notes[i].kind));
    out += R"(,"message":)";
    append_string(out, diagnostic.notes[i].message);
    out += '}';
  }
  out += R"(],"suggestions":[)";
  for (u32 i = 0; i < diagnostic.suggestion_count; ++i) {
    const Suggestion& suggestion = diagnostic.suggestions[i];
    if (i != 0) {
      out += ',';
    }
    out += R"({"message":)";
    append_string(out, suggestion.message);
    out += R"(,"kind":)";
    append_string(out, fix_kind_name(suggestion.kind));
    out += R"(,"applicability":)";
    append_string(out, applicability_name(suggestion.applicability));
    out += R"(,"edits":[)";
    for (u32 j = 0; j < suggestion.edit_count; ++j) {
      if (j != 0) {
        out += ',';
      }
      const TextEdit& edit = suggestion.edits[j];
      out += R"({"file":)";
      const FileInfo info = file_info(edit.span.file, sources, options);
      append_file(out, info);
      out += R"(,"range":)";
      append_range(out, edit.span.file, edit.span, info, index);
      out += R"(,"replacement":)";
      append_string(out, edit.replacement);
      out += '}';
    }
    out += "]}";
  }
  out += R"(],"details":)";
  if (diagnostic.details == nullptr) {
    out += "null";
  } else {
    out += R"({"kind":)";
    switch (diagnostic.details->kind) {
      case Hint::Kind::StdDependency:
        out += R"("std_dependency","member":)";
        append_string(out, diagnostic.details->text);
        break;
    }
    out += '}';
  }
  out += R"(,"incomplete":)";
  append_bool(out, diagnostic.incomplete);
  out += '}';
}

void append_diagnostics_json(std::string& out,
                             const DiagBag* bag,
                             const source::SourceManager* sources,
                             i18n::Language language,
                             const Diagnostic* extra,
                             const RenderOptions& options,
                             LineIndex* lines) {
  LineIndex local;
  LineIndex& index = lines == nullptr ? local : *lines;
  out += '[';
  u32 index_in_array = 0;
  const auto append_one = [&](const Diagnostic& diagnostic) {
    if (index_in_array > 0) {
      out += ',';
    }
    ++index_in_array;
    append_diagnostic_json(out, diagnostic, sources, options, &index);
  };
  if (bag != nullptr) {
    bag->for_each(append_one);
    const u32 dropped = bag->dropped_count();
    if (dropped > 0) {
      append_one(
          message(Severity::Note, dropped_diagnostics_note(dropped, language)));
    }
  }
  if (extra != nullptr) {
    append_one(*extra);
  }
  out += ']';
}

}  // namespace diag
