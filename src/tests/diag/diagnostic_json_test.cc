// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <string>
#include <string_view>
#include <utility>

#include "diag/bag.h"
#include "diag/builder.h"
#include "diag/diagnostic.h"
#include "diag/json.h"
#include "diag/origin.h"
#include "diag/render.h"
#include "diag/span.h"
#include "diag/stage.h"
#include "doctest/doctest.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/mem/arena.h"
#include "i18n/language.h"
#include "source/source.h"
#include "text/json.h"

namespace diag {

namespace {

struct Fixture {
  mem::Arena arena;
  DiagBag bag{arena, i18n::Language::EnUs};
  source::SourceManager sources;
  source::FileId file = sources.add_virtual("main.al", "x := foo\n");

  Fixture() { arena.reserve(1u << 20); }
};

text::JsonValue parse(std::string_view input) {
  base::Result<text::JsonValue, text::JsonError> parsed =
      text::parse_json(input);
  CHECK(parsed.is_ok());
  return std::move(parsed).unwrap();
}

const text::JsonValue& field(const text::JsonValue& value,
                             std::string_view name) {
  const text::JsonValue* const found = value.find(name);
  CHECK(found != nullptr);
  if (found == nullptr) {
    static const text::JsonValue missing;
    return missing;
  }
  return *found;
}

std::string one(const Diagnostic& diagnostic,
                const source::SourceManager* sources,
                const RenderOptions& options = {}) {
  std::string out;
  append_diagnostic_json(out, diagnostic, sources, options);
  return out;
}

}  // namespace

TEST_CASE("Json v2 carries the complete rich diagnostic") {
  Fixture f;
  const Span span{.file = f.file, .offset = 5, .length = 3};
  DiagnosticBuilder builder = f.bag.build_untranslated(
      Severity::Error, Stage::Analyzer, 16, span, "bad call");
  builder.related(span, "used here", AnnotationRole::Evaluation)
      .help("replace it")
      .suggestion(Suggestion{.message = "use bar",
                             .kind = FixKind::QuickFix,
                             .applicability = Applicability::MachineApplicable},
                  {TextEdit{span, "bar"}})
      .details(Hint{Hint::Kind::StdDependency, "text"});
  const Diagnostic* diagnostic = f.bag.at(builder.emit());
  CHECK(diagnostic != nullptr);
  if (diagnostic == nullptr) {
    return;
  }

  const text::JsonValue document = parse(one(*diagnostic, &f.sources));
  CHECK(field(document, "severity").as_string() == "error");
  CHECK(field(document, "code").find("component")->as_string() == "analyzer");
  CHECK(field(document, "code").find("id")->as_number() == 16);
  CHECK(field(document, "check_name").is_null());
  CHECK(field(document, "primary").is_object());
  const text::JsonValue& origin = field(field(document, "primary"), "origin");
  CHECK(field(origin, "kind").as_string() == "text");
  CHECK(field(origin, "file").as_string() == "main.al");
  const text::JsonValue& range = field(origin, "range");
  CHECK(field(range, "byte_offset").as_number() == 5);
  CHECK(field(range, "byte_length").as_number() == 3);
  CHECK(field(range, "start").find("line")->as_number() == 1);
  CHECK(field(range, "start").find("column")->as_number() == 6);
  CHECK(field(range, "end").find("column")->as_number() == 9);
  CHECK(field(document, "related").as_array().size() == 1);
  CHECK(field(document, "related").as_array()[0].find("role")->as_string() ==
        "evaluation");
  CHECK(field(document, "notes").as_array()[0].find("kind")->as_string() ==
        "help");
  const text::JsonValue& suggestion =
      field(document, "suggestions").as_array()[0];
  CHECK(field(suggestion, "applicability").as_string() == "machine_applicable");
  CHECK(field(suggestion, "edits")
            .as_array()[0]
            .find("replacement")
            ->as_string() == "bar");
  CHECK(field(document, "details").find("kind")->as_string() ==
        "std_dependency");
  CHECK(field(document, "incomplete").as_bool() == false);
}

TEST_CASE("Json v2 carries no-source origins") {
  Fixture f;
  DiagnosticBuilder builder =
      f.bag.build_untranslated(Severity::Error, Stage::Pipeline, 2, "bad flag");
  ArgumentOrigin argument =
      argument_origin(4, "--backend=bad").storage.argument;
  argument.has_name = true;
  argument.name = "--backend";
  argument.value_index = 5;
  argument.has_value = true;
  argument.value = "bad";
  Origin origin;
  origin.kind = OriginKind::Argument;
  origin.storage.argument = argument;
  builder.primary(origin);
  const Diagnostic* diagnostic = f.bag.at(builder.emit());
  CHECK(diagnostic != nullptr);
  if (diagnostic == nullptr) {
    return;
  }
  const text::JsonValue document = parse(one(*diagnostic, &f.sources));
  const text::JsonValue& origin_json =
      field(field(document, "primary"), "origin");
  CHECK(field(origin_json, "kind").as_string() == "argument");
  CHECK(field(origin_json, "argv_index").as_number() == 4);
  CHECK(field(origin_json, "value_index").as_number() == 5);
  CHECK(field(origin_json, "name").as_string() == "--backend");
  CHECK(field(origin_json, "value").as_string() == "bad");
}

TEST_CASE("Json v2 resolves configuration and captures a process") {
  Fixture f;
  RenderOptions options;
  options.configuration.backend = "direct";
  ProcessOrigin process;
  process.tool = "linker";
  process.program = "clang";
  const std::string_view args[] = {"clang", "-o", "app"};
  process.argv = args;
  process.argument_count = 3;
  process.status = ProcessStatus::Exit;
  process.status_code = 1;
  process.has_status_code = true;
  process.standard_error = CapturedOutput{
      .prefix = "bad\n", .suffix = {}, .total_bytes = 4, .truncated = false};
  DiagnosticBuilder builder = f.bag.build_untranslated(
      Severity::Error, Stage::Pipeline, 3, "link failed");
  builder.primary(process_origin(process));
  const Diagnostic* diagnostic = f.bag.at(builder.emit());
  CHECK(diagnostic != nullptr);
  if (diagnostic == nullptr) {
    return;
  }
  const text::JsonValue document = parse(one(*diagnostic, &f.sources, options));
  const text::JsonValue& origin = field(field(document, "primary"), "origin");
  CHECK(field(origin, "kind").as_string() == "process");
  CHECK(field(origin, "status").find("kind")->as_string() == "exit");
  CHECK(field(origin, "status").find("code")->as_number() == 1);
  CHECK(field(origin, "argv").as_array().size() == 3);
  CHECK(field(origin, "stderr").find("total_bytes")->as_number() == 4);
}

TEST_CASE("Json v2 carries path and configuration origins") {
  Fixture f;
  DiagnosticBuilder builder = f.bag.build_untranslated(
      Severity::Error, Stage::Pipeline, 4, "write failed");
  builder.primary(path_origin("/tmp/out", PathOperation::Write,
                              IoError{.kind = IoErrorKind::PermissionDenied,
                                      .system_code = 0,
                                      .system_message = {},
                                      .has_system_code = false}));
  const Diagnostic* diagnostic = f.bag.at(builder.emit());
  CHECK(diagnostic != nullptr);
  if (diagnostic == nullptr) {
    return;
  }
  RenderOptions options;
  options.path_base = "/tmp";
  const text::JsonValue document = parse(one(*diagnostic, &f.sources, options));
  const text::JsonValue& origin = field(field(document, "primary"), "origin");
  CHECK(field(origin, "kind").as_string() == "path");
  CHECK(field(origin, "path").as_string() == "out");
  CHECK(field(origin, "operation").as_string() == "write");
  CHECK(field(origin, "error").find("kind")->as_string() ==
        "permission_denied");

  DiagnosticBuilder configured = f.bag.build_untranslated(
      Severity::Error, Stage::Pipeline, 5, "unsupported");
  configured.primary(configuration_origin(ConfigurationField::Backend,
                                          SelectionReason::Default));
  const Diagnostic* selected = f.bag.at(configured.emit());
  CHECK(selected != nullptr);
  if (selected == nullptr) {
    return;
  }
  options.configuration.backend = "direct";
  const text::JsonValue choice = parse(one(*selected, &f.sources, options));
  const text::JsonValue& backend = field(field(choice, "primary"), "origin");
  CHECK(field(backend, "kind").as_string() == "configuration");
  CHECK(field(backend, "value").as_string() == "direct");
}

TEST_CASE("Json v2 keeps null and empty fields stable") {
  const Diagnostic diagnostic = message(Severity::Error, "bad");
  const text::JsonValue document = parse(one(diagnostic, nullptr));
  CHECK(field(document, "code").is_null());
  CHECK(field(document, "check_name").is_null());
  CHECK(field(document, "primary").is_null());
  CHECK(field(document, "related").as_array().empty());
  CHECK(field(document, "notes").as_array().empty());
  CHECK(field(document, "suggestions").as_array().empty());
  CHECK(field(document, "details").is_null());
  CHECK(field(document, "incomplete").as_bool() == false);
}

}  // namespace diag
