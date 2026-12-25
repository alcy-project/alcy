// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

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
#include "doctest/doctest.h"
#include "fpag/base/result.h"
#include "fpag/io/temp_dir.h"
#include "i18n/language.h"
#include "linter/config.h"
#include "linter/fix.h"
#include "linter/level.h"
#include "linter/lint.h"
#include "linter/rule.h"
#include "path/path.h"
#include "pipeline/pipeline_context.h"
#include "source/source.h"
#include "tests/util/test_util.h"

namespace linter {

namespace {

// The config an empty TOML document produces: every rule at its default
// level, which is what a case that does not care about configuration
// wants.
LintConfig default_config(pipeline::PipelineContext& ctx) {
  base::Result<LintConfig, diag::Reported> parsed =
      parse_lint_config("", "<test>", source::UNKNOWN_FILE, ctx.bag, ctx.arena);
  CHECK(parsed.is_ok());
  return std::move(parsed).unwrap();
}

LintConfig config_from(pipeline::PipelineContext& ctx, std::string_view toml) {
  base::Result<LintConfig, diag::Reported> parsed = parse_lint_config(
      toml, "<test>", source::UNKNOWN_FILE, ctx.bag, ctx.arena);
  CHECK(parsed.is_ok());
  return std::move(parsed).unwrap();
}

u32 findings_for(const diag::DiagBag& bag, std::string_view rule) {
  u32 count = 0;
  bag.for_each([&](const diag::Diagnostic& finding) {
    if (finding.check_name == rule) {
      ++count;
    }
  });
  return count;
}

// The source text a finding points at, which is what says the rule
// flagged the name it meant to.
std::string_view finding_text(const pipeline::PipelineContext& ctx,
                              std::string_view rule) {
  std::string_view text;
  ctx.bag.for_each([&](const diag::Diagnostic& finding) {
    const std::optional<diag::Span> primary = finding.primary_text_span();
    if (text.empty() && finding.check_name == rule && primary.has_value()) {
      const std::optional<std::string_view> bytes =
          ctx.sources.bytes(primary->file);
      if (bytes.has_value()) {
        text = bytes->substr(primary->offset, primary->length);
      }
    }
  });
  return text;
}

// The repair a finding of one rule carries, or null when it offers
// none. A case asserts the bytes a client would write, not just that a
// repair exists.
const diag::TextEdit* fix_for(const diag::DiagBag& bag, std::string_view rule) {
  const diag::TextEdit* fix = nullptr;
  bag.for_each([&](const diag::Diagnostic& finding) {
    const diag::Suggestion* suggestion = finding.first_suggestion();
    if (finding.check_name == rule && suggestion != nullptr &&
        suggestion->edit_count == 1) {
      fix = suggestion->edits;
    }
  });
  return fix;
}

// A two-module package under proj/: the manifest names main and util,
// and a case supplies both files. Returns the unused-import findings,
// or nullopt when setup or linting failed.
constexpr std::string_view IMPORT_MANIFEST =
    "[package]\nname = \"demo\"\nversion = \"0.1.0\"\nlicense = \"\"\n\n"
    "[modules]\ninclude = [\"main\", \"util\"]\n\n"
    "[[bin]]\nname = \"demo\"\npath = \"main.al\"\n";

// A package that selects the standard library's core: the facade's
// names are in scope without a use, so an explicit import of one is
// the same import twice.
constexpr std::string_view STD_MANIFEST =
    "[package]\nname = \"demo\"\nversion = \"0.1.0\"\nlicense = \"\"\n\n"
    "[modules]\ninclude = [\"main\"]\n\n"
    "[dependencies]\n\"alcy/std/core\" = {}\n\n"
    "[[bin]]\nname = \"demo\"\npath = \"main.al\"\n";

// The core selection plus a local module whose function shadows a name
// the prelude offers: the use names the module's own function.
constexpr std::string_view SHADOW_MANIFEST =
    "[package]\nname = \"demo\"\nversion = \"0.1.0\"\nlicense = \"\"\n\n"
    "[modules]\ninclude = [\"main\", \"util\"]\n\n"
    "[dependencies]\n\"alcy/std/core\" = {}\n\n"
    "[[bin]]\nname = \"demo\"\npath = \"main.al\"\n";

std::optional<u32> unused_imports(io::TempDir& dir,
                                  std::string_view util,
                                  std::string_view main,
                                  std::string_view config_toml = {}) {
  if (!dir.write_file("proj/alcy.toml", IMPORT_MANIFEST) ||
      !dir.write_file("proj/util.al", util) ||
      !dir.write_file("proj/main.al", main)) {
    return std::nullopt;
  }
  pipeline::PipelineContext ctx{i18n::Language::EnUs};
  base::Result<path::Path, path::PathError> root =
      path::Path::from_native(dir.join("proj"));
  if (root.is_err()) {
    return std::nullopt;
  }
  const path::Path root_path = std::move(root).unwrap();
  base::Result<source::FileId, source::SourceError> manifest =
      ctx.sources.load(root_path.join("alcy.toml").as_view());
  if (manifest.is_err()) {
    return std::nullopt;
  }
  base::Result<LintConfig, diag::Reported> config = parse_lint_config(
      config_toml, "<test>", source::UNKNOWN_FILE, ctx.bag, ctx.arena);
  if (config.is_err()) {
    return std::nullopt;
  }
  base::Result<LintOutcome, diag::Reported> result =
      lint_package(ctx, root_path, std::move(manifest).unwrap(), "alcy.toml",
                   std::move(config).unwrap());
  if (result.is_err()) {
    return std::nullopt;
  }
  return findings_for(ctx.bag, "unused-import");
}

struct Run {
  pipeline::PipelineContext ctx;
  LintOutcome outcome{};

  Run() : ctx(i18n::Language::EnUs) {}

  // Runs without asserting success, for a case that checks the failure
  // itself.
  bool attempt(std::string_view source, const LintConfig& config) {
    base::Result<LintOutcome, diag::Reported> result =
        lint_source(ctx, "test.al", source, config);
    if (result.is_err()) {
      return false;
    }
    outcome = std::move(result).unwrap();
    return true;
  }

  void operator()(std::string_view source, const LintConfig& config) {
    CHECK(attempt(source, config));
  }
};

}  // namespace

TEST_CASE("unused-import reports an import no path names") {
  io::TempDir dir = io::TempDir::create_unique("alcy_linter_import_");
  const std::optional<u32> unused = unused_imports(
      dir, "pub fn helper() -> i32 {\n  ret 1\n}\n",
      "use self::util::helper\n\nfn main() -> i32 {\n  ret 0\n}\n");
  CHECK(unused.has_value());
  if (unused.has_value()) {
    CHECK(*unused == 1);
  }
}

TEST_CASE("unused-import groups several imports into one finding") {
  io::TempDir dir = io::TempDir::create_unique("alcy_linter_import_group_");
  CHECK(dir.write_file("proj/alcy.toml", IMPORT_MANIFEST));
  CHECK(dir.write_file("proj/util.al",
                       "pub fn helper() -> i32 {\n  ret 1\n}\npub fn helper2() "
                       "-> i32 {\n  ret 2\n}\n"));
  CHECK(dir.write_file("proj/main.al",
                       "use self::util::helper\nuse self::util::helper2\n\nfn "
                       "main() -> i32 {\n  ret 0\n}\n"));
  pipeline::PipelineContext ctx{i18n::Language::EnUs};
  base::Result<path::Path, path::PathError> root =
      path::Path::from_native(dir.join("proj"));
  CHECK(root.is_ok());
  const path::Path root_path = std::move(root).unwrap();
  base::Result<source::FileId, source::SourceError> manifest =
      ctx.sources.load(root_path.join("alcy.toml").as_view());
  CHECK(manifest.is_ok());
  base::Result<LintOutcome, diag::Reported> result =
      lint_package(ctx, root_path, std::move(manifest).unwrap(), "alcy.toml",
                   default_config(ctx));
  CHECK(result.is_ok());
  // One diagnostic carries both findings: the message names them, the
  // snippet marks the second span as a related label, and the repair is
  // one suggestion with one edit per import.
  CHECK(findings_for(ctx.bag, "unused-import") == 1);
  ctx.bag.for_each([&](const diag::Diagnostic& finding) {
    if (finding.check_name != "unused-import") {
      return;
    }
    CHECK(finding.message == "unused imports: helper, helper2");
    CHECK(finding.primary.message == "unused import");
    CHECK(finding.related_count == 1);
    CHECK(finding.related[0].message == "unused import");
    CHECK(finding.suggestion_count == 1);
    CHECK(finding.suggestions[0].edit_count == 2);
    CHECK(finding.suggestions[0].edits[0].replacement.empty());
    CHECK(finding.suggestions[0].edits[1].replacement.empty());
  });
  // The fixer applies the whole group: two edits, one per import.
  const std::vector<FileEdits> files = collect_fixes(ctx);
  CHECK(files.size() == 1);
  if (files.size() == 1) {
    // A package's sources carry their path from the file table, so the
    // file names the temp root it was linted under.
    CHECK(files[0].path.find("main.al") != std::string::npos);
    CHECK(files[0].edits.size() == 2);
  }
}

TEST_CASE("unused-import leaves an import a value path names") {
  io::TempDir dir = io::TempDir::create_unique("alcy_linter_import_used_");
  const std::optional<u32> unused = unused_imports(
      dir, "pub fn helper() -> i32 {\n  ret 1\n}\n",
      "use self::util::helper\n\nfn main() -> i32 {\n  ret helper()\n}\n");
  CHECK(unused.has_value());
  if (unused.has_value()) {
    CHECK(*unused == 0);
  }
}

TEST_CASE("unused-import leaves a type only a generic bound names") {
  io::TempDir dir = io::TempDir::create_unique("alcy_linter_import_bound_");
  const std::optional<u32> unused =
      unused_imports(dir, "pub spec Show {\n  fn show(self: Self) -> i32;\n}\n",
                     "use self::util::Show\n\n"
                     "fn f<T: Show>(x: T) -> i32 {\n  ret 0\n}\n\n"
                     "fn main() -> i32 {\n  ret 0\n}\n");
  CHECK(unused.has_value());
  if (unused.has_value()) {
    CHECK(*unused == 0);
  }
}

TEST_CASE("redundant-import reports an import the prelude already provides") {
  io::TempDir dir = io::TempDir::create_unique("alcy_linter_redundant_");
  if (!dir.write_file("proj/alcy.toml", STD_MANIFEST) ||
      !dir.write_file(
          "proj/main.al",
          "use core::all\n\nfn main() -> i32 {\n  ret if all(\n"
          "      [2i32].iter(), [](x: &i32) -> *x > 1i32) { 1 } else { 0 }\n"
          "}\n")) {
    return;
  }
  pipeline::PipelineContext ctx{i18n::Language::EnUs};
  base::Result<path::Path, path::PathError> root =
      path::Path::from_native(dir.join("proj"));
  CHECK(root.is_ok());
  if (root.is_err()) {
    return;
  }
  const path::Path root_path = std::move(root).unwrap();
  base::Result<source::FileId, source::SourceError> manifest =
      ctx.sources.load(root_path.join("alcy.toml").as_view());
  CHECK(manifest.is_ok());
  if (manifest.is_err()) {
    return;
  }
  base::Result<LintConfig, diag::Reported> config =
      parse_lint_config({}, "<test>", source::UNKNOWN_FILE, ctx.bag, ctx.arena);
  CHECK(config.is_ok());
  if (config.is_err()) {
    return;
  }
  base::Result<LintOutcome, diag::Reported> result =
      lint_package(ctx, root_path, std::move(manifest).unwrap(), "alcy.toml",
                   std::move(config).unwrap());
  CHECK(result.is_ok());
  if (result.is_err()) {
    return;
  }
  CHECK(findings_for(ctx.bag, "redundant-import") == 1);
  // The finding covers the whole use item, which is what an editor
  // grays and what the fix removes; the message still names `all`.
  CHECK(finding_text(ctx, "redundant-import") == "use core::all");
  const diag::TextEdit* fix = fix_for(ctx.bag, "redundant-import");
  CHECK(fix != nullptr);
  if (fix != nullptr) {
    CHECK(fix->replacement.empty());
    CHECK(ctx.sources.bytes(fix->span.file).has_value());
  }
}

TEST_CASE("redundant-import groups several imports into one finding") {
  io::TempDir dir = io::TempDir::create_unique("alcy_linter_redundant_grp_");
  CHECK(dir.write_file("proj/alcy.toml", STD_MANIFEST));
  CHECK(dir.write_file("proj/main.al",
                       "use core::all\nuse core::any\n\nfn main() -> i32 {\n"
                       "  a := all([2i32].iter(), [](x: &i32) -> *x > 1i32)\n"
                       "  b := any([3i32].iter(), [](x: &i32) -> *x > 2i32)\n"
                       "  ret if a { 1 } else if b { 2 } else { 0 }\n}\n"));
  pipeline::PipelineContext ctx{i18n::Language::EnUs};
  base::Result<path::Path, path::PathError> root =
      path::Path::from_native(dir.join("proj"));
  CHECK(root.is_ok());
  const path::Path root_path = std::move(root).unwrap();
  base::Result<source::FileId, source::SourceError> manifest =
      ctx.sources.load(root_path.join("alcy.toml").as_view());
  CHECK(manifest.is_ok());
  base::Result<LintOutcome, diag::Reported> result =
      lint_package(ctx, root_path, std::move(manifest).unwrap(), "alcy.toml",
                   default_config(ctx));
  CHECK(result.is_ok());
  CHECK(findings_for(ctx.bag, "redundant-import") == 1);
  ctx.bag.for_each([&](const diag::Diagnostic& finding) {
    if (finding.check_name != "redundant-import") {
      return;
    }
    CHECK(finding.message == "redundant imports: all, any");
    CHECK(finding.primary.message == "redundant import");
    // One label for the second member, and the prelude note beside the
    // primary span.
    CHECK(finding.related_count == 2);
    CHECK(finding.related[0].message == "redundant import");
    CHECK(finding.related[1].message ==
          "the prelude puts this name in scope, so the import adds nothing");
    CHECK(finding.suggestion_count == 1);
    CHECK(finding.suggestions[0].edit_count == 2);
  });
  const std::vector<FileEdits> files = collect_fixes(ctx);
  CHECK(files.size() == 1);
  if (files.size() == 1) {
    CHECK(files[0].edits.size() == 2);
  }
}

TEST_CASE("redundant-import leaves an aliased use alone") {
  io::TempDir dir = io::TempDir::create_unique("alcy_linter_redundant_alias_");
  if (!dir.write_file("proj/alcy.toml", STD_MANIFEST) ||
      !dir.write_file(
          "proj/main.al",
          "use core::all as every\n\nfn main() -> i32 {\n  ret if every(\n"
          "      [2i32].iter(), [](x: &i32) -> *x > 1i32) { 1 } else { 0 }\n"
          "}\n")) {
    return;
  }
  pipeline::PipelineContext ctx{i18n::Language::EnUs};
  base::Result<path::Path, path::PathError> root =
      path::Path::from_native(dir.join("proj"));
  CHECK(root.is_ok());
  if (root.is_err()) {
    return;
  }
  const path::Path root_path = std::move(root).unwrap();
  base::Result<source::FileId, source::SourceError> manifest =
      ctx.sources.load(root_path.join("alcy.toml").as_view());
  CHECK(manifest.is_ok());
  if (manifest.is_err()) {
    return;
  }
  base::Result<LintConfig, diag::Reported> config =
      parse_lint_config({}, "<test>", source::UNKNOWN_FILE, ctx.bag, ctx.arena);
  CHECK(config.is_ok());
  if (config.is_err()) {
    return;
  }
  base::Result<LintOutcome, diag::Reported> result =
      lint_package(ctx, root_path, std::move(manifest).unwrap(), "alcy.toml",
                   std::move(config).unwrap());
  CHECK(result.is_ok());
  if (result.is_err()) {
    return;
  }
  CHECK(findings_for(ctx.bag, "redundant-import") == 0);
}

TEST_CASE("redundant-import leaves a shadow with another target alone") {
  io::TempDir dir = io::TempDir::create_unique("alcy_linter_redundant_shadow_");
  if (!dir.write_file("proj/alcy.toml", SHADOW_MANIFEST) ||
      !dir.write_file("proj/util.al",
                      "pub fn all() -> bool {\n  ret true\n}\n") ||
      !dir.write_file(
          "proj/main.al",
          "use self::util::all\n\nfn main() -> i32 {\n  ret if all() {\n"
          "    0\n  } else {\n    1\n  }\n}\n")) {
    return;
  }
  pipeline::PipelineContext ctx{i18n::Language::EnUs};
  base::Result<path::Path, path::PathError> root =
      path::Path::from_native(dir.join("proj"));
  CHECK(root.is_ok());
  if (root.is_err()) {
    return;
  }
  const path::Path root_path = std::move(root).unwrap();
  base::Result<source::FileId, source::SourceError> manifest =
      ctx.sources.load(root_path.join("alcy.toml").as_view());
  CHECK(manifest.is_ok());
  if (manifest.is_err()) {
    return;
  }
  base::Result<LintConfig, diag::Reported> config =
      parse_lint_config({}, "<test>", source::UNKNOWN_FILE, ctx.bag, ctx.arena);
  CHECK(config.is_ok());
  if (config.is_err()) {
    return;
  }
  base::Result<LintOutcome, diag::Reported> result =
      lint_package(ctx, root_path, std::move(manifest).unwrap(), "alcy.toml",
                   std::move(config).unwrap());
  CHECK(result.is_ok());
  if (result.is_err()) {
    return;
  }
  // The use names the module's own function, not the prelude's: the
  // shadow is a decision, not a duplicate, so neither rule reports it.
  CHECK(findings_for(ctx.bag, "redundant-import") == 0);
  CHECK(findings_for(ctx.bag, "unused-import") == 0);
}

TEST_CASE("unused-variable names the binding") {
  Run run;
  run("fn main() -> i32 {\n  unused := 1\n  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "unused-variable") == 1);
  CHECK(finding_text(run.ctx, "unused-variable") == "unused");
}

TEST_CASE("a rule set to allow reports nothing") {
  Run run;
  run("fn main() -> i32 {\n  unused := 1\n  ret 0\n}\n",
      config_from(run.ctx, "[rules]\nunused-variable = \"allow\"\n"));
  CHECK(findings_for(run.ctx.bag, "unused-variable") == 0);
}

TEST_CASE("a rule set to deny fails the run") {
  Run run;
  run("fn main() -> i32 {\n  unused := 1\n  ret 0\n}\n",
      config_from(run.ctx, "[rules]\nunused-variable = \"deny\"\n"));
  CHECK(findings_for(run.ctx.bag, "unused-variable") == 1);
  CHECK(run.ctx.bag.has_errors());
  CHECK(run.outcome.error_count == 1);
}

TEST_CASE("unused-mut flags a mut that is only read") {
  Run run;
  run("fn main() -> i32 {\n  mut x := 1\n  println(\"{}\", x)\n  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "unused-mut") == 1);
  CHECK(finding_text(run.ctx, "unused-mut") == "x");
}

TEST_CASE("unused-variable groups several bindings into one finding") {
  Run run;
  run("fn main() -> i32 {\n  a := 1\n  b := 2\n  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "unused-variable") == 1);
  run.ctx.bag.for_each([&](const diag::Diagnostic& finding) {
    if (finding.check_name != "unused-variable") {
      return;
    }
    CHECK(finding.message == "unused variables: a, b");
    CHECK(finding.primary.message == "unused variable");
    // One label for the second member, and the underscore advice
    // beside the primary span.
    CHECK(finding.related_count == 2);
    CHECK(finding.related[0].message == "unused variable");
    CHECK(finding.related[1].message ==
          "if this is intentional, prefix the name with an underscore");
  });
}

TEST_CASE("unused-variable keeps a parameter group its own") {
  Run run;
  run("fn f(a: i32, b: i32, c: i32) -> i32 {\n  ret a\n}\n\n"
      "fn main() -> i32 {\n  ret f(1, 2, 3)\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "unused-variable") == 1);
  run.ctx.bag.for_each([&](const diag::Diagnostic& finding) {
    if (finding.check_name != "unused-variable") {
      return;
    }
    CHECK(finding.message == "unused parameters: b, c");
  });
}

TEST_CASE("unused-mut groups several bindings into one finding") {
  Run run;
  run("fn main() -> i32 {\n  mut a := 1\n  mut b := 2\n"
      "  println(\"{}{}\", a, b)\n  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "unused-mut") == 1);
  run.ctx.bag.for_each([&](const diag::Diagnostic& finding) {
    if (finding.check_name != "unused-mut") {
      return;
    }
    CHECK(finding.message == "variables that need not be mutable: a, b");
  });
}

TEST_CASE("unused-mut accepts a reassigned binding") {
  Run run;
  run("fn main() -> i32 {\n  mut x := 1\n  x = 2\n  println(\"{}\", x)\n"
      "  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "unused-mut") == 0);
}

TEST_CASE("while-true reports a while over the literal true") {
  Run run;
  run("fn main() -> i32 {\n  while true {\n    break\n  }\n  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "while-true") == 1);
}

TEST_CASE("self-comparison reports identical operands") {
  Run run;
  run("fn main() -> i32 {\n  n := 1\n  if n == n {\n    println(\"x\")\n  }\n"
      "  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "self-comparison") == 1);
}

TEST_CASE("double-negation reports a repeated operator") {
  Run run;
  run("fn main() -> i32 {\n  b := true\n  if !!b {\n    println(\"x\")\n  }\n"
      "  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "double-negation") == 1);
}

TEST_CASE("double-negation offers the repair that unwraps it") {
  Run run;
  run("fn main() -> i32 {\n  b := true\n  if !!b {\n    ret 1\n  }\n"
      "  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "double-negation") == 1);
  const diag::TextEdit* fix = fix_for(run.ctx.bag, "double-negation");
  CHECK(fix != nullptr);
  if (fix != nullptr) {
    CHECK(fix->replacement == "b");
  }
}

TEST_CASE("double-negation reports without a repair it cannot prove") {
  Run run;
  // The wrapped side is a comparison, which does not bind tightly; the
  // rule reports but leaves the bytes alone.
  run("fn main() -> i32 {\n  a := 1\n  b := 2\n"
      "  if !!(a == b) {\n    ret 1\n  }\n  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "double-negation") == 1);
  CHECK(fix_for(run.ctx.bag, "double-negation") == nullptr);
}

TEST_CASE("nested-if reports an if whose only statement is an if") {
  Run run;
  run("fn main() -> i32 {\n  a := true\n  b := true\n  if a {\n    if b {\n"
      "      println(\"x\")\n    }\n  }\n  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "nested-if") == 1);
}

TEST_CASE("nested-if states the two tests as one") {
  Run run;
  run("fn main() -> i32 {\n  a := true\n  b := true\n  if a {\n    if b {\n"
      "      ret 1\n    }\n  }\n  ret 0\n}\n",
      default_config(run.ctx));
  const diag::TextEdit* fix = fix_for(run.ctx.bag, "nested-if");
  CHECK(fix != nullptr);
  if (fix != nullptr) {
    CHECK(fix->replacement == "if a && b {\n      ret 1\n    }");
  }
}

TEST_CASE("nested-if wraps a condition looser than the join") {
  Run run;
  run("fn main() -> i32 {\n  a := 1\n  b := 2\n"
      "  if a > 0 || b > 0 {\n    if a > 1 {\n      ret 1\n    }\n  }\n"
      "  ret 0\n}\n",
      default_config(run.ctx));
  const diag::TextEdit* fix = fix_for(run.ctx.bag, "nested-if");
  CHECK(fix != nullptr);
  if (fix != nullptr) {
    CHECK(fix->replacement.starts_with("if (a > 0 || b > 0) && a > 1 {"));
  }
}

TEST_CASE("nested-if reports without a repair for a pattern test") {
  Run run;
  // The outer test binds a pattern rather than reading a value, so the
  // two cannot be joined; the finding stays and carries no repair.
  run("fn f(o: Option<i32>) -> i32 {\n  if Option::Some(a) := o {\n"
      "    if a > 0 {\n      ret 1\n    }\n  }\n  ret 0\n}\n\n"
      "fn main() -> i32 {\n  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "nested-if") == 1);
  CHECK(fix_for(run.ctx.bag, "nested-if") == nullptr);
}

TEST_CASE("nested-if leaves a block that binds before the inner if") {
  Run run;
  // The binding is what the inner test reads, so stating the two tests
  // as one condition would leave it out of the block.
  run("fn main() -> i32 {\n  a := true\n  if a {\n    n := 1\n"
      "    if n > 0 {\n      println(\"x\")\n    }\n  }\n  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "nested-if") == 0);
  CHECK(fix_for(run.ctx.bag, "nested-if") == nullptr);
}

TEST_CASE("nested-if keeps a comment between the braces") {
  Run run;
  // The repair rewrites the outer if whole, so it is offered only when
  // the bytes it does not reproduce are blank.
  run("fn main() -> i32 {\n  a := true\n  b := true\n  if a {\n"
      "    // only when b\n    if b {\n      ret 1\n    }\n  }\n"
      "  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "nested-if") == 1);
  CHECK(fix_for(run.ctx.bag, "nested-if") == nullptr);
}

TEST_CASE("useless-cast reports a cast to the value's own type") {
  Run run;
  run("fn main() -> i32 {\n  n := 1\n  m := n as i32\n  ret m\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "useless-cast") == 1);
  const diag::TextEdit* fix = fix_for(run.ctx.bag, "useless-cast");
  CHECK(fix != nullptr);
  if (fix != nullptr) {
    CHECK(fix->replacement == "n");
  }
}

TEST_CASE("useless-cast leaves the type of a prefixed literal to the cast") {
  Run run;
  // The target reaches the digits through the `-` and the `~`, so both
  // casts state the type rather than convert the value.
  run("fn main() -> i32 {\n  a: isize := -5 as isize\n  b := ~0 as u32\n"
      "  if a != 0 && b != 0 {\n    ret 1\n  }\n  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "useless-cast") == 0);
  CHECK(fix_for(run.ctx.bag, "useless-cast") == nullptr);
}

TEST_CASE("useless-cast reports a cast of a prefixed bool literal") {
  Run run;
  // A `!` gives the literal a type of its own, so the cast converts
  // nothing and the repair drops it.
  run("fn main() -> i32 {\n  b := !true as bool\n  if b {\n    ret 1\n"
      "  }\n  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "useless-cast") == 1);
  const diag::TextEdit* fix = fix_for(run.ctx.bag, "useless-cast");
  CHECK(fix != nullptr);
  if (fix != nullptr) {
    CHECK(fix->replacement == "!true");
  }
}

TEST_CASE(
    "negative-to-unsigned reports a negative literal cast to an unsigned "
    "type") {
  Run run;
  run("fn main() -> i32 {\n  k := -1 as u32\n  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "negative-to-unsigned") == 1);
  // The wrap is defined behavior the reader may have meant, so the
  // finding prescribes no spelling.
  CHECK(fix_for(run.ctx.bag, "negative-to-unsigned") == nullptr);
}

TEST_CASE("negative-to-unsigned reports a narrow target too") {
  Run run;
  run("fn main() -> i32 {\n  k := -128 as u8\n  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "negative-to-unsigned") == 1);
}

TEST_CASE("negative-to-unsigned leaves a signed target alone") {
  Run run;
  run("fn main() -> i32 {\n  k := -1 as isize\n  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "negative-to-unsigned") == 0);
}

TEST_CASE("negative-to-unsigned leaves a zero magnitude alone") {
  Run run;
  run("fn main() -> i32 {\n  a := -00 as u32\n  b := -0x0 as u32\n"
      "  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "negative-to-unsigned") == 0);
}

TEST_CASE("negative-to-unsigned leaves a positive literal alone") {
  Run run;
  run("fn main() -> i32 {\n  k := 1 as u32\n  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "negative-to-unsigned") == 0);
}

TEST_CASE("float-equality is off until it is asked for") {
  Run run;
  const std::string_view source =
      "fn main() -> i32 {\n  a := 1.0f64\n  b := 2.0f64\n"
      "  if a == b {\n    ret 1\n  }\n  ret 0\n}\n";
  run(source, default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "float-equality") == 0);
  Run asked;
  asked(source, config_from(asked.ctx, "[rules]\nfloat-equality = \"warn\"\n"));
  CHECK(findings_for(asked.ctx.bag, "float-equality") == 1);
}

TEST_CASE("needless-borrow reports a borrow of a shared reference") {
  Run run;
  run("fn main() -> i32 {\n  n := 7\n  r := &n\n  s := &*r\n  ret *s\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "needless-borrow") == 1);
  const diag::TextEdit* fix = fix_for(run.ctx.bag, "needless-borrow");
  CHECK(fix != nullptr);
  if (fix != nullptr) {
    CHECK(fix->replacement == "r");
  }
}

TEST_CASE("lossy-cast reports a narrowing cast when asked") {
  Run run;
  const std::string_view source =
      "fn main() -> i32 {\n  big := 300i64\n  small := big as i32\n  ret "
      "small\n}\n";
  run(source, default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "lossy-cast") == 0);
  Run asked;
  asked(source, config_from(asked.ctx, "[rules]\nlossy-cast = \"warn\"\n"));
  CHECK(findings_for(asked.ctx.bag, "lossy-cast") == 1);
}

TEST_CASE("bool-comparison simplifies a literal comparison") {
  Run run;
  run("fn main() -> i32 {\n  b := true\n  if b == true {\n    ret 1\n  }\n"
      "  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "bool-comparison") == 1);
  const diag::TextEdit* fix = fix_for(run.ctx.bag, "bool-comparison");
  CHECK(fix != nullptr);
  if (fix != nullptr) {
    CHECK(fix->replacement == "b");
  }
}

TEST_CASE("bool-comparison negates a false comparison") {
  Run run;
  run("fn main() -> i32 {\n  b := true\n  if b == false {\n    ret 1\n  }\n"
      "  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "bool-comparison") == 1);
  const diag::TextEdit* fix = fix_for(run.ctx.bag, "bool-comparison");
  CHECK(fix != nullptr);
  if (fix != nullptr) {
    CHECK(fix->replacement == "!b");
  }
}

TEST_CASE("bool-comparison leaves an integer comparison alone") {
  Run run;
  run("fn main() -> i32 {\n  n := 1\n  if n == 1 {\n    ret 1\n  }\n"
      "  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "bool-comparison") == 0);
}

TEST_CASE("unreachable-code reports the statement after a break") {
  Run run;
  // The rule is off by default because lowering warns about the same
  // expression, so the case turns it on.
  run("fn main() {\n  loop {\n    break\n    println(\"dead\")\n  }\n}\n",
      config_from(run.ctx, "[rules]\nunreachable-code = \"warn\"\n"));
  CHECK(findings_for(run.ctx.bag, "unreachable-code") == 1);
}

TEST_CASE("too-many-arguments reads its option") {
  Run run;
  const std::string_view source =
      "fn f(a: i32, b: i32) -> i32 {\n  ret a\n}\n"
      "fn main() -> i32 {\n  ret 0\n}\n";
  run(source, config_from(run.ctx,
                          "[rules]\ntoo-many-arguments = { level = \"warn\", "
                          "max-args = 1 }\n"));
  CHECK(findings_for(run.ctx.bag, "too-many-arguments") == 1);
}

TEST_CASE("missing-docs is off until it is asked for") {
  Run run;
  const std::string_view source =
      "pub fn documented_elsewhere() -> i32 {\n  ret 0\n}\n"
      "fn main() -> i32 {\n  ret 0\n}\n";
  run(source, default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "missing-docs") == 0);
  Run asked;
  asked(source, config_from(asked.ctx, "[rules]\nmissing-docs = \"warn\"\n"));
  CHECK(findings_for(asked.ctx.bag, "missing-docs") == 1);
}

TEST_CASE("an unknown rule is a config error") {
  pipeline::PipelineContext ctx{i18n::Language::EnUs};
  base::Result<LintConfig, diag::Reported> parsed =
      parse_lint_config("[rules]\nnot-a-rule = \"warn\"\n", "lint.toml",
                        source::UNKNOWN_FILE, ctx.bag, ctx.arena);
  CHECK(parsed.is_err());
  CHECK(ctx.bag.has_errors());
}

TEST_CASE("an unknown rule in lint.toml suggests the closest rule") {
  pipeline::PipelineContext ctx{i18n::Language::EnUs};
  constexpr std::string_view BYTES = "[rules]\nunused-variabl = \"warn\"\n";
  base::Result<LintConfig, diag::Reported> parsed =
      parse_lint_config(BYTES, "lint.toml", /*file=*/1, ctx.bag, ctx.arena);
  CHECK(parsed.is_err());
  CHECK(tests::has_suggestion(
      ctx.bag, "unknown lint rule `unused-variabl` in lint.toml",
      "did you mean `unused-variable`?", "unused-variable",
      diag::Span{1, static_cast<u32>(BYTES.find("unused-variabl")),
                 static_cast<u32>(std::string_view("unused-variabl").size())}));
}

TEST_CASE("an unknown level in lint.toml suggests the closest level") {
  pipeline::PipelineContext ctx{i18n::Language::EnUs};
  constexpr std::string_view BYTES = "level = \"wran\"\n";
  base::Result<LintConfig, diag::Reported> parsed =
      parse_lint_config(BYTES, "lint.toml", /*file=*/1, ctx.bag, ctx.arena);
  CHECK(parsed.is_err());
  CHECK(tests::has_suggestion(
      ctx.bag, "unknown lint level `wran` in lint.toml", "did you mean `warn`?",
      "warn",
      diag::Span{1, static_cast<u32>(BYTES.find("wran")),
                 static_cast<u32>(std::string_view("wran").size())}));
}

TEST_CASE("an unknown level is a config error") {
  pipeline::PipelineContext ctx{i18n::Language::EnUs};
  base::Result<LintConfig, diag::Reported> parsed =
      parse_lint_config("[rules]\nunused-variable = \"loud\"\n", "lint.toml",
                        source::UNKNOWN_FILE, ctx.bag, ctx.arena);
  CHECK(parsed.is_err());
  CHECK(ctx.bag.has_errors());
}

TEST_CASE("an unknown config key is an error") {
  pipeline::PipelineContext ctx{i18n::Language::EnUs};
  base::Result<LintConfig, diag::Reported> parsed =
      parse_lint_config("frobnicator = 3\n", "lint.toml", source::UNKNOWN_FILE,
                        ctx.bag, ctx.arena);
  CHECK(parsed.is_err());
  CHECK(ctx.bag.has_errors());
}

TEST_CASE("an unknown rule option is an error") {
  pipeline::PipelineContext ctx{i18n::Language::EnUs};
  base::Result<LintConfig, diag::Reported> parsed =
      parse_lint_config("[rules]\nunused-variable = { frobnicator = 3 }\n",
                        "lint.toml", source::UNKNOWN_FILE, ctx.bag, ctx.arena);
  CHECK(parsed.is_err());
  CHECK(ctx.bag.has_errors());
}

TEST_CASE("borrow-checks = false lints a program the borrow pass refuses") {
  const std::string_view source =
      "fn main() -> i32 {\n"
      "  mut n := 7\n"
      "  unused := 1\n"
      "  r := &n\n"
      "  m := &mut n\n"
      "  *m = 1\n"
      "  ret *r\n"
      "}\n";
  Run strict;
  CHECK(!strict.attempt(source, default_config(strict.ctx)));
  Run fast;
  CHECK(fast.attempt(source, config_from(fast.ctx, "borrow-checks = false\n")));
  CHECK(findings_for(fast.ctx.bag, "unused-variable") == 1);
}

TEST_CASE("a non-boolean borrow-checks is a config error") {
  pipeline::PipelineContext ctx{i18n::Language::EnUs};
  base::Result<LintConfig, diag::Reported> parsed =
      parse_lint_config("borrow-checks = \"yes\"\n", "lint.toml",
                        source::UNKNOWN_FILE, ctx.bag, ctx.arena);
  CHECK(parsed.is_err());
  CHECK(ctx.bag.has_errors());
}

TEST_CASE("ignore silences a name a rule would report") {
  Run run;
  const std::string_view source =
      "fn main() -> i32 {\n  unused := 1\n  ret 0\n}\n";
  run(source, config_from(run.ctx,
                          "[rules]\nunused-variable = { level = \"warn\", "
                          "ignore = [\"unused\"] }\n"));
  CHECK(findings_for(run.ctx.bag, "unused-variable") == 0);
  Run control;
  control(source, default_config(control.ctx));
  CHECK(findings_for(control.ctx.bag, "unused-variable") == 1);
}

TEST_CASE("a non-array ignore is a config error") {
  pipeline::PipelineContext ctx{i18n::Language::EnUs};
  base::Result<LintConfig, diag::Reported> parsed =
      parse_lint_config("[rules]\nunused-variable = { ignore = \"unused\" }\n",
                        "lint.toml", source::UNKNOWN_FILE, ctx.bag, ctx.arena);
  CHECK(parsed.is_err());
  CHECK(ctx.bag.has_errors());
}

TEST_CASE("ignore silences an unused import") {
  io::TempDir dir = io::TempDir::create_unique("alcy_linter_import_ignore_");
  const std::optional<u32> unused = unused_imports(
      dir, "pub fn helper() -> i32 {\n  ret 1\n}\n",
      "use self::util::helper\n\nfn main() -> i32 {\n  ret 0\n}\n",
      "[rules]\nunused-import = { level = \"warn\", "
      "ignore = [\"helper\"] }\n");
  CHECK(unused.has_value());
  if (unused.has_value()) {
    CHECK(*unused == 0);
  }
}

TEST_CASE("unused-field reports a field no expression reads") {
  Run run;
  run("struct P { used: i32, unused: i32 }\n\n"
      "fn main() -> i32 {\n  p := P { used: 1, unused: 2 }\n  ret p.used\n}\n",
      config_from(run.ctx, "[rules]\nunused-field = \"warn\"\n"));
  CHECK(findings_for(run.ctx.bag, "unused-field") == 1);
}

TEST_CASE("unused-field leaves a read field alone") {
  Run run;
  run("struct P { a: i32, b: i32 }\n\n"
      "fn main() -> i32 {\n  p := P { a: 1, b: 2 }\n  ret p.a + p.b\n}\n",
      config_from(run.ctx, "[rules]\nunused-field = \"warn\"\n"));
  CHECK(findings_for(run.ctx.bag, "unused-field") == 0);
}

TEST_CASE("unused-field counts a destructuring pattern as a read") {
  Run run;
  run("struct P { a: i32, b: i32 }\n\n"
      "fn f(p: P) -> i32 {\n"
      "  ret match p { P { a, b } => a + b }\n}\n\n"
      "fn main() -> i32 {\n  ret f(P { a: 1, b: 2 })\n}\n",
      config_from(run.ctx, "[rules]\nunused-field = \"warn\"\n"));
  CHECK(findings_for(run.ctx.bag, "unused-field") == 0);
}

TEST_CASE("unused-field leaves a pub struct and pub field alone") {
  Run run;
  run("pub struct P { pub used: i32, spare: i32 }\n\n"
      "fn main() -> i32 {\n  p := P { used: 1, spare: 2 }\n  ret p.used\n}\n",
      config_from(run.ctx, "[rules]\nunused-field = \"warn\"\n"));
  CHECK(findings_for(run.ctx.bag, "unused-field") == 1);
}

TEST_CASE("unused-field is off until it is asked for") {
  Run run;
  run("struct P { used: i32, unused: i32 }\n\n"
      "fn main() -> i32 {\n  p := P { used: 1, unused: 2 }\n  ret p.used\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "unused-field") == 0);
}

TEST_CASE("deny-warnings makes a warning an error") {
  Run run;
  run("fn main() -> i32 {\n  unused := 1\n  ret 0\n}\n",
      config_from(run.ctx, "deny-warnings = true\n"));
  CHECK(findings_for(run.ctx.bag, "unused-variable") == 1);
  CHECK(run.ctx.bag.has_errors());
}

TEST_CASE("a non-boolean deny-warnings is a config error") {
  pipeline::PipelineContext ctx{i18n::Language::EnUs};
  base::Result<LintConfig, diag::Reported> parsed =
      parse_lint_config("deny-warnings = \"yes\"\n", "lint.toml",
                        source::UNKNOWN_FILE, ctx.bag, ctx.arena);
  CHECK(parsed.is_err());
  CHECK(ctx.bag.has_errors());
}

TEST_CASE("deny-warnings leaves a silenced rule silent") {
  Run run;
  // shadow is allow by default; deny-warnings promotes what fires and
  // must not turn the rule on.
  run("fn main() -> i32 {\n  x := 1\n  if x > 0 {\n    x := 2\n    ret x\n  }\n"
      "  ret x\n}\n",
      config_from(run.ctx, "deny-warnings = true\n"));
  CHECK(findings_for(run.ctx.bag, "shadow") == 0);
}

TEST_CASE("a command-line override edits the resolved table") {
  pipeline::PipelineContext ctx{i18n::Language::EnUs};
  LintConfig config =
      config_from(ctx, "[rules]\nunused-variable = \"allow\"\n");
  const u32 named = rule_index("unused-variable");
  CHECK(config.setting(named).level == LintLevel::Allow);
  CHECK(apply_override(config, "unused-variable", LintLevel::Deny));
  CHECK(config.setting(named).level == LintLevel::Deny);
  CHECK(apply_override(config, "all", LintLevel::Allow));
  for (u32 i = 0; i < all_rules().size(); ++i) {
    CHECK(config.setting(i).level == LintLevel::Allow);
  }
  CHECK(!apply_override(config, "no-such-rule", LintLevel::Warn));
}

TEST_CASE("misordered-members reports a pub field below a private one") {
  Run run;
  run("struct P {\n  pub used: i32,\n  spare: i32,\n  pub extra: i32,\n}\n\n"
      "fn main() -> i32 {\n  p := P { used: 1, spare: 2, extra: 3 }\n"
      "  ret p.used + p.spare + p.extra\n}\n",
      config_from(run.ctx, "[rules]\nmisordered-members = \"warn\"\n"));
  CHECK(findings_for(run.ctx.bag, "misordered-members") == 1);
  CHECK(finding_text(run.ctx, "misordered-members") == "extra");
}

TEST_CASE("misordered-members leaves the grouped order alone") {
  Run run;
  run("struct P {\n  pub used: i32,\n  pub extra: i32,\n  spare: i32,\n}\n\n"
      "fn main() -> i32 {\n  p := P { used: 1, spare: 2, extra: 3 }\n"
      "  ret p.used + p.spare + p.extra\n}\n",
      config_from(run.ctx, "[rules]\nmisordered-members = \"warn\"\n"));
  CHECK(findings_for(run.ctx.bag, "misordered-members") == 0);
}

TEST_CASE("misordered-members is off until it is asked for") {
  Run run;
  run("struct P {\n  pub used: i32,\n  spare: i32,\n  pub extra: i32,\n}\n\n"
      "fn main() -> i32 {\n  p := P { used: 1, spare: 2, extra: 3 }\n"
      "  ret p.used + p.spare + p.extra\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "misordered-members") == 0);
}

TEST_CASE("misordered-members leaves single-section structs alone") {
  Run run;
  run("struct P {\n  a: i32,\n  b: i32,\n}\n\n"
      "fn main() -> i32 {\n  p := P { a: 1, b: 2 }\n  ret p.a + p.b\n}\n",
      config_from(run.ctx, "[rules]\nmisordered-members = \"warn\"\n"));
  CHECK(findings_for(run.ctx.bag, "misordered-members") == 0);
}

TEST_CASE("misordered-members reports a pub method below a private one") {
  Run run;
  run("struct P {\n  pub used: i32,\n}\n\nimpl P {\n"
      "  pub fn new() -> P {\n    ret P { used: 1 }\n  }\n\n"
      "  fn helper(self: &P) -> i32 {\n    ret self.used\n  }\n\n"
      "  pub fn extra(self: &P) -> i32 {\n    ret self.helper()\n  }\n}\n\n"
      "fn main() -> i32 {\n  p := P::new()\n  ret p.extra()\n}\n",
      config_from(run.ctx, "[rules]\nmisordered-members = \"warn\"\n"));
  CHECK(findings_for(run.ctx.bag, "misordered-members") == 1);
  CHECK(finding_text(run.ctx, "misordered-members") == "extra");
}

TEST_CASE("misordered-members leaves a spec impl's methods alone") {
  Run run;
  // Which methods a spec impl names is the spec's decision; the impl
  // orders nothing.
  run("spec Show {\n  fn show(self: Self) -> i32;\n}\n\n"
      "struct P { x: i32 }\n\nimpl Show for P {\n"
      "  fn show(self: Self) -> i32 {\n    ret self.x\n  }\n}\n\n"
      "fn draw<T: Show>(x: T) -> i32 {\n  ret x.show()\n}\n\n"
      "fn main() -> i32 {\n  ret draw(P { x: 1 })\n}\n",
      config_from(run.ctx, "[rules]\nmisordered-members = \"warn\"\n"));
  CHECK(findings_for(run.ctx.bag, "misordered-members") == 0);
}

TEST_CASE("misordered-members reads the module's own sections") {
  Run run;
  run("fn helper() -> i32 {\n  ret 1\n}\n\n"
      "pub fn api() -> i32 {\n  ret helper()\n}\n\n"
      "fn main() -> i32 {\n  ret api()\n}\n",
      config_from(run.ctx, "[rules]\nmisordered-members = \"warn\"\n"));
  CHECK(findings_for(run.ctx.bag, "misordered-members") == 1);
  CHECK(finding_text(run.ctx, "misordered-members") == "api");
}

TEST_CASE("misordered-members lets impl blocks sit between sections") {
  Run run;
  // An impl block carries no pub section of its own - its methods were
  // ordered above - so it neither opens nor closes the module's
  // private section.
  run("pub struct P {\n  pub used: i32,\n}\n\nimpl P {\n"
      "  fn helper(self: &P) -> i32 {\n    ret self.used\n  }\n}\n\n"
      "pub fn make() -> P {\n  ret P { used: 1 }\n}\n\n"
      "fn main() -> i32 {\n  p := make()\n  ret p.used\n}\n",
      config_from(run.ctx, "[rules]\nmisordered-members = \"warn\"\n"));
  CHECK(findings_for(run.ctx.bag, "misordered-members") == 0);
}

TEST_CASE("unreachable-pattern reports an arm below a wildcard") {
  Run run;
  run("fn f(x: i32) -> i32 {\n  ret match x {\n    _ => 1,\n    0 => 2,\n  }\n}"
      "\n\nfn main() -> i32 {\n  ret f(0)\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "unreachable-pattern") == 1);
  CHECK(finding_text(run.ctx, "unreachable-pattern") == "0");
}

TEST_CASE("unreachable-pattern reports an arm below a binding") {
  Run run;
  run("fn f(x: i32) -> i32 {\n  ret match x {\n    y => y,\n    0 => 2,\n  }\n}"
      "\n\nfn main() -> i32 {\n  ret f(0)\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "unreachable-pattern") == 1);
}

TEST_CASE("unreachable-pattern reports every dead arm") {
  Run run;
  run("fn f(x: i32) -> i32 {\n  ret match x {\n    _ => 1,\n    1 => 2,\n    2 "
      "=> 3,\n"
      "  }\n}\n\nfn main() -> i32 {\n  ret f(0)\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "unreachable-pattern") == 2);
}

TEST_CASE("unreachable-pattern leaves a guarded anything-pattern alone") {
  Run run;
  // The guard tests after the pattern binds, so the arms below the
  // guarded wildcard are still reachable.
  run("fn f(x: i32) -> i32 {\n  ret match x {\n    _ if x > 0 => 1,\n    0 => "
      "2,\n"
      "    _ => 3,\n  }\n}\n\nfn main() -> i32 {\n  ret f(0)\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "unreachable-pattern") == 0);
}

TEST_CASE("unreachable-pattern reports a repeated literal") {
  Run run;
  run("fn f(x: i32) -> i32 {\n  ret match x {\n    1 => 1,\n    1 => 2,\n"
      "    _ => 3,\n  }\n}\n\nfn main() -> i32 {\n  ret f(0)\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "unreachable-pattern") == 1);
}

TEST_CASE("unreachable-pattern leaves a guarded repeat alone") {
  Run run;
  // The guard tests after the pattern binds, so the arm below still runs.
  run("fn f(x: i32) -> i32 {\n  ret match x {\n    1 if x > 5 => 1,\n    1 => "
      "2,"
      "\n    _ => 3,\n  }\n}\n\nfn main() -> i32 {\n  ret f(0)\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "unreachable-pattern") == 0);
}

TEST_CASE("unreachable-pattern keeps literals of opposite sign apart") {
  Run run;
  run("fn f(x: i32) -> i32 {\n  ret match x {\n    -1 => 1,\n    1 => 2,\n"
      "    _ => 3,\n  }\n}\n\nfn main() -> i32 {\n  ret f(0)\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "unreachable-pattern") == 0);
}

TEST_CASE("unreachable-pattern leaves enum variants alone") {
  Run run;
  // An uppercase or qualified name is a unit variant, not a binding, so
  // no arm here covers the ones below it.
  run("enum E {\n  A,\n  B,\n}\n\nfn f(e: E) -> i32 {\n  ret match e {\n"
      "    E::A => 1,\n    E::B => 2,\n  }\n}\n\nfn main() -> i32 {\n"
      "  ret f(E::A)\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "unreachable-pattern") == 0);
}

TEST_CASE("unused-variant reports a variant nothing constructs") {
  Run run;
  run("enum Color {\n  Red,\n  Green,\n  Blue,\n}\n\n"
      "fn paint(c: Color) -> i32 {\n  ret match c {\n    Color::Red => 1,\n"
      "    Color::Green => 2,\n    Color::Blue => 3,\n  }\n}\n\n"
      "fn main() -> i32 {\n  ret paint(Color::Red)\n}\n",
      config_from(run.ctx, "[rules]\nunused-variant = \"warn\"\n"));
  CHECK(findings_for(run.ctx.bag, "unused-variant") == 1);
  run.ctx.bag.for_each([&](const diag::Diagnostic& finding) {
    if (finding.check_name != "unused-variant") {
      return;
    }
    CHECK(finding.message ==
          "never-constructed variants of Color: Green, Blue");
    CHECK(finding.primary.message == "never constructed");
    CHECK(finding.related_count == 1);
  });
  // Traversal order: the first dead variant is Green.
  CHECK(finding_text(run.ctx, "unused-variant") == "Green");
}

TEST_CASE("unused-variant leaves a constructed variant alone") {
  Run run;
  run("enum Color {\n  Red,\n  Green,\n}\n\n"
      "fn main() -> i32 {\n  r := Color::Red\n  g := Color::Green\n"
      "  ret 0\n}\n",
      config_from(run.ctx, "[rules]\nunused-variant = \"warn\"\n"));
  CHECK(findings_for(run.ctx.bag, "unused-variant") == 0);
}

TEST_CASE("unused-variant is off until it is asked for") {
  Run run;
  run("enum Color {\n  Red,\n  Green,\n}\n\nfn main() -> i32 {\n"
      "  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "unused-variant") == 0);
}

TEST_CASE("unused-variant leaves a pub enum alone") {
  Run run;
  run("pub enum Color {\n  Red,\n  Green,\n}\n\nfn main() -> i32 {\n"
      "  ret 0\n}\n",
      config_from(run.ctx, "[rules]\nunused-variant = \"warn\"\n"));
  CHECK(findings_for(run.ctx.bag, "unused-variant") == 0);
}

TEST_CASE("needless-bool reports an if that returns its condition") {
  Run run;
  run("fn f(c: bool) -> bool {\n  if c {\n    ret true\n  } else {\n"
      "    ret false\n  }\n}\n\nfn main() -> i32 {\n  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "needless-bool") == 1);
  const diag::TextEdit* fix = fix_for(run.ctx.bag, "needless-bool");
  CHECK(fix != nullptr);
  if (fix != nullptr) {
    CHECK(fix->replacement == "ret c");
  }
}

TEST_CASE("needless-bool inverts the swapped pair") {
  Run run;
  run("fn f(c: bool) -> bool {\n  if c {\n    ret false\n  } else {\n"
      "    ret true\n  }\n}\n\nfn main() -> i32 {\n  ret 0\n}\n",
      default_config(run.ctx));
  const diag::TextEdit* fix = fix_for(run.ctx.bag, "needless-bool");
  CHECK(fix != nullptr);
  if (fix != nullptr) {
    CHECK(fix->replacement == "ret !(c)");
  }
}

TEST_CASE("needless-bool leaves agreeing branches alone") {
  Run run;
  run("fn f(c: bool) -> bool {\n  if c {\n    ret true\n  } else {\n"
      "    ret true\n  }\n}\n\nfn main() -> i32 {\n  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "needless-bool") == 0);
}

TEST_CASE("needless-bool leaves a one-armed if alone") {
  Run run;
  run("fn f(c: bool) -> bool {\n  if c {\n    ret true\n  }\n  ret false\n}"
      "\n\nfn main() -> i32 {\n  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "needless-bool") == 0);
}

TEST_CASE("an allow attribute silences the rule on its item") {
  Run run;
  run("#[allow(\"unused-variable\", reason = \"kept\")]\n"
      "fn main() -> i32 {\n  unused := 1\n  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "unused-variable") == 0);
  CHECK(findings_for(run.ctx.bag, "unused-allow") == 0);
}

TEST_CASE("an allow attribute naming another rule silences nothing") {
  Run run;
  run("#[allow(\"unused-mut\", reason = \"kept\")]\n"
      "fn main() -> i32 {\n  unused := 1\n  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "unused-variable") == 1);
}

TEST_CASE("an allow entry that silences nothing is reported") {
  Run run;
  run("#[allow(\"unused-variable\", reason = \"kept\")]\n"
      "fn main() -> i32 {\n  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "unused-variable") == 0);
  CHECK(findings_for(run.ctx.bag, "unused-allow") == 1);
}

TEST_CASE("an allow for a rule the configuration silenced is stale") {
  Run run;
  run("#[allow(\"unused-variable\", reason = \"kept\")]\n"
      "fn main() -> i32 {\n  unused := 1\n  ret 0\n}\n",
      config_from(run.ctx, "[rules]\nunused-variable = \"allow\"\n"));
  CHECK(findings_for(run.ctx.bag, "unused-variable") == 0);
  CHECK(findings_for(run.ctx.bag, "unused-allow") == 1);
}

TEST_CASE("an allow naming an unknown rule is an error") {
  Run run;
  run("#[allow(\"no-such-rule\", reason = \"kept\")]\n"
      "fn main() -> i32 {\n  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(run.ctx.bag.error_count() == 1);
  CHECK(findings_for(run.ctx.bag, "unused-allow") == 0);
}

TEST_CASE("an allow naming a close rule suggests it") {
  Run run;
  run("#[allow(\"unused-variabl\", reason = \"kept\")]\n"
      "fn main() -> i32 {\n  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(tests::has_suggestion(
      run.ctx.bag, "unknown lint rule `unused-variabl` in #[allow]",
      "did you mean `unused-variable`?", "unused-variable"));
}

TEST_CASE("a line comment no longer silences anything") {
  Run run;
  run("fn main() -> i32 {\n"
      "  unused := 1 // alcy-lint-ignore\n  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "unused-variable") == 1);
}

TEST_CASE("an allow on an impl covers its methods") {
  Run run;
  run("struct P { x: i32 }\n\n"
      "#[allow(\"unused-variable\", reason = \"kept\")]\n"
      "impl P {\n"
      "  fn get(self: Self) -> i32 {\n    unused := 1\n    ret self.x\n  "
      "}\n}\n\n"
      "fn main() -> i32 {\n  p := P { x: 1 }\n  ret p.get()\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "unused-variable") == 0);
  CHECK(findings_for(run.ctx.bag, "unused-allow") == 0);
}

TEST_CASE("an allow on a field covers the field's finding") {
  Run run;
  run("struct P {\n"
      "  #[allow(\"unused-field\", reason = \"read through the raw "
      "pointer\")]\n"
      "  n: i32,\n}\n\n"
      "fn main() -> i32 {\n  p := P { n: 1 }\n  ret 0\n}\n",
      config_from(run.ctx, "[rules]\nunused-field = \"warn\"\n"));
  CHECK(findings_for(run.ctx.bag, "unused-field") == 0);
  CHECK(findings_for(run.ctx.bag, "unused-allow") == 0);
}

TEST_CASE("an allow covers a finding reported after the walk") {
  Run run;
  run("#[allow(\"dead-code\", reason = \"called from the bench harness\")]\n"
      "fn orphaned() -> i32 {\n  ret 1\n}\n\n"
      "fn main() -> i32 {\n  ret 0\n}\n",
      config_from(run.ctx, "[rules]\ndead-code = \"warn\"\n"));
  CHECK(findings_for(run.ctx.bag, "dead-code") == 0);
  CHECK(findings_for(run.ctx.bag, "unused-allow") == 0);
}

TEST_CASE("an allow beats a deny in the configuration") {
  Run run;
  run("#[allow(\"unused-variable\", reason = \"kept\")]\n"
      "fn main() -> i32 {\n  unused := 1\n  ret 0\n}\n",
      config_from(run.ctx, "[rules]\nunused-variable = \"deny\"\n"));
  CHECK(findings_for(run.ctx.bag, "unused-variable") == 0);
  CHECK(run.ctx.bag.error_count() == 0);
}

TEST_CASE("an unused-allow entry silences stale entries, not itself") {
  Run run;
  run("#[allow(\"unused-variable\", reason = \"kept\")]\n"
      "#[allow(\"unused-allow\", reason = \"the stale entries here are "
      "known\")]\n"
      "fn main() -> i32 {\n  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "unused-allow") == 0);
}

TEST_CASE("a lone unused-allow entry is itself reported") {
  Run run;
  run("#[allow(\"unused-allow\", reason = \"kept\")]\n"
      "fn main() -> i32 {\n  ret 0\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "unused-allow") == 1);
}

TEST_CASE("dead-code reports an uncalled private function") {
  Run run;
  run("fn main() -> i32 {\n  ret 0\n}\n\n"
      "fn orphaned() -> i32 {\n  ret 1\n}\n",
      config_from(run.ctx, "[rules]\ndead-code = \"warn\"\n"));
  CHECK(findings_for(run.ctx.bag, "dead-code") == 1);
}

TEST_CASE("dead-code groups several functions into one finding") {
  Run run;
  run("fn helper() -> i32 {\n  ret 1\n}\n\nfn helper2() -> i32 {\n"
      "  ret 2\n}\n\nfn main() -> i32 {\n  ret 0\n}\n",
      config_from(run.ctx, "[rules]\ndead-code = \"warn\"\n"));
  CHECK(findings_for(run.ctx.bag, "dead-code") == 1);
  run.ctx.bag.for_each([&](const diag::Diagnostic& finding) {
    if (finding.check_name != "dead-code") {
      return;
    }
    CHECK(finding.message ==
          "functions that are never called: helper, helper2");
    CHECK(finding.primary.message == "never called");
    CHECK(finding.related_count == 2);
  });
}

TEST_CASE("dead-code leaves a called function alone") {
  Run run;
  run("fn main() -> i32 {\n  ret used()\n}\n\n"
      "fn used() -> i32 {\n  ret 1\n}\n",
      config_from(run.ctx, "[rules]\ndead-code = \"warn\"\n"));
  CHECK(findings_for(run.ctx.bag, "dead-code") == 0);
}

TEST_CASE("dead-code is off until it is asked for") {
  Run run;
  run("fn main() -> i32 {\n  ret 0\n}\n\n"
      "fn orphaned() -> i32 {\n  ret 1\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "dead-code") == 0);
}

TEST_CASE("dead-code leaves a pub function and the entry point alone") {
  Run run;
  run("fn main() -> i32 {\n  ret 0\n}\n\n"
      "pub fn api() -> i32 {\n  ret 1\n}\n",
      config_from(run.ctx, "[rules]\ndead-code = \"warn\"\n"));
  CHECK(findings_for(run.ctx.bag, "dead-code") == 0);
}

TEST_CASE("dead-code counts a method call as reaching its method") {
  Run run;
  run("struct P { x: i32 }\n\nimpl P {\n"
      "  fn get(self: Self) -> i32 {\n    ret self.x\n  }\n}\n\n"
      "fn main() -> i32 {\n  p := P { x: 1 }\n  ret p.get()\n}\n",
      config_from(run.ctx, "[rules]\ndead-code = \"warn\"\n"));
  CHECK(findings_for(run.ctx.bag, "dead-code") == 0);
}

TEST_CASE("dead-code reports an uncalled method") {
  Run run;
  run("struct P { x: i32 }\n\nimpl P {\n"
      "  fn unused_method(self: Self) -> i32 {\n    ret self.x\n  }\n}\n\n"
      "fn main() -> i32 {\n  p := P { x: 1 }\n  ret p.x\n}\n",
      config_from(run.ctx, "[rules]\ndead-code = \"warn\"\n"));
  CHECK(findings_for(run.ctx.bag, "dead-code") == 1);
}

TEST_CASE("dead-code reads the goal package only") {
  // A single-file lint stages the standard library; the rule must not
  // report the toolchain's own functions, whatever its level.
  Run run;
  run("fn main() -> i32 {\n  x := 1\n  ret x\n}\n",
      config_from(run.ctx, "[rules]\ndead-code = \"warn\"\n"));
  CHECK(findings_for(run.ctx.bag, "dead-code") == 0);
}

TEST_CASE("while-true offers a machine-applicable repair") {
  Run run;
  run("fn main() -> i32 {\n  mut n := 0\n  while true {\n"
      "    n = n + 1\n    if n > 3 {\n      break\n    }\n  }\n"
      "  ret n\n}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "while-true") == 1);
  const diag::TextEdit* fix = nullptr;
  run.ctx.bag.for_each([&](const diag::Diagnostic& finding) {
    const diag::Suggestion* suggestion = finding.first_suggestion();
    if (finding.check_name == "while-true" && suggestion != nullptr &&
        suggestion->edit_count == 1) {
      fix = suggestion->edits;
    }
  });
  CHECK(fix != nullptr);
  if (fix != nullptr) {
    CHECK(fix->replacement == "loop");
    // The repair covers the keyword and the condition it replaces.
    CHECK(fix->span.length == 10);
  }
}

TEST_CASE("apply_edits rewrites non-overlapping spans") {
  const std::string_view original = "abcdef";
  const std::array<TextEdit, 2> edits = {
      TextEdit{.offset = 1, .length = 2, .replacement = "X"},
      TextEdit{.offset = 4, .length = 1, .replacement = ""},
  };
  const EditOutcome out =
      apply_edits(original, std::span<const TextEdit>(edits));
  CHECK(out.text == "aXdf");
  CHECK(out.applied == 2);
}

TEST_CASE("apply_edits drops an edit that overlaps an earlier one") {
  const std::string_view original = "abcdef";
  // The second edit starts inside the first; applying it would write
  // bytes neither repair chose.
  const std::array<TextEdit, 2> edits = {
      TextEdit{.offset = 1, .length = 3, .replacement = "X"},
      TextEdit{.offset = 2, .length = 2, .replacement = "Y"},
  };
  const EditOutcome out =
      apply_edits(original, std::span<const TextEdit>(edits));
  CHECK(out.text == "aXef");
  CHECK(out.applied == 1);
}

TEST_CASE("apply_edits drops an edit outside the file") {
  const std::string_view original = "abc";
  const std::array<TextEdit, 1> edits = {
      TextEdit{.offset = 4, .length = 1, .replacement = "X"},
  };
  const EditOutcome out =
      apply_edits(original, std::span<const TextEdit>(edits));
  CHECK(out.text == "abc");
  CHECK(out.applied == 0);
}

TEST_CASE("a walk after the check reads a desugared fn parameter") {
  // The desugarer grows the item's generic list for a `fn(...)`
  // spelling; the walk runs on the item list the check left behind.
  Run run;
  run("fn apply(f: fn (i32) -> i32, x: i32) -> i32 {\n"
      "  unused := 1\n"
      "  ret f(x)\n"
      "}\n",
      default_config(run.ctx));
  CHECK(findings_for(run.ctx.bag, "unused-variable") == 1);
}

TEST_CASE("collect_fixes names the file and the repair") {
  Run run;
  run("fn main() -> i32 {\n  while true {\n    break\n  }\n  ret 0\n}\n",
      default_config(run.ctx));
  const std::vector<FileEdits> files = collect_fixes(run.ctx);
  CHECK(files.size() == 1);
  if (files.size() == 1) {
    CHECK(files[0].path == "test.al");
    CHECK(files[0].edits.size() == 1);
    if (!files[0].edits.empty()) {
      CHECK(files[0].edits[0].replacement == "loop");
    }
  }
}

}  // namespace linter
