// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "parser/attribute.h"

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ast/ast.h"
#include "diag/bag.h"
#include "diag/diagnostic.h"
#include "doctest/doctest.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/mem/arena.h"
#include "i18n/language.h"
#include "lexer/lexer.h"
#include "lexer/token.h"
#include "parser/parser.h"
#include "source/source.h"
#include "tests/util/test_util.h"

namespace {

constexpr parser::BuildFacts LINUX_X86_64{.os = "linux",
                                          .arch = "x86_64",
                                          .freestanding = false};
constexpr parser::BuildFacts LINUX_AARCH64{.os = "linux",
                                           .arch = "aarch64",
                                           .freestanding = false};
constexpr parser::BuildFacts WINDOWS_X86_64{.os = "windows",
                                            .arch = "x86_64",
                                            .freestanding = false};
constexpr parser::BuildFacts WASI_WASM32{.os = "wasi",
                                         .arch = "wasm32",
                                         .width_bits = 32,
                                         .freestanding = false};
constexpr parser::BuildFacts LINUX_FREESTANDING{.os = "linux",
                                                .arch = "x86_64",
                                                .freestanding = true};

struct Fixture {
  mem::Arena arena;
  ast::AstArena ast;
  diag::DiagBag bag{arena, i18n::Language::EnUs};

  Fixture() { arena.reserve(1u << 20); }
};

struct ParseResult {
  std::span<const ast::ItemIdx> items;
  bool ok;
};

ParseResult parse_with(std::string_view bytes,
                       parser::BuildFacts facts,
                       Fixture& f) {
  lexer::Lexer lexer(bytes, source::UNKNOWN_FILE, f.bag);
  std::vector<lexer::Token> tokens;
  lexer.tokenize(tokens);
  parser::Parser parser(
      std::span<const lexer::Token>(tokens.data(), tokens.size()), bytes,
      source::UNKNOWN_FILE, f.ast, f.bag, facts);
  base::Result<std::span<const ast::ItemIdx>, diag::Reported> parsed =
      parser.parse();
  if (parsed.is_err()) {
    return {{}, false};
  }
  auto items = std::move(parsed).unwrap();
  return {items, !f.bag.has_errors()};
}

}  // namespace

TEST_CASE("A when gate matching the target keeps the item") {
  Fixture f;
  ParseResult r =
      parse_with("#[when(target.os == \"linux\")]\nfn x() -> i32 { ret 1 }\n",
                 LINUX_X86_64, f);
  CHECK(r.ok);
  CHECK(r.items.size() == 1);
}

TEST_CASE("A when gate not matching the target drops the item") {
  Fixture f;
  ParseResult r =
      parse_with("#[when(target.os == \"windows\")]\nfn x() -> i32 { ret 1 }\n",
                 LINUX_X86_64, f);
  CHECK(r.items.size() == 0);
}

TEST_CASE("The arch axis selects on the target's architecture") {
  Fixture f;
  ParseResult r = parse_with(
      "#[when(target.arch == \"wasm32\")]\nfn x() -> i32 { ret 1 }\n",
      LINUX_X86_64, f);
  CHECK(r.items.size() == 0);
  Fixture g;
  ParseResult s = parse_with(
      "#[when(target.arch == \"wasm32\")]\nfn x() -> i32 { ret 1 }\n",
      WASI_WASM32, g);
  CHECK(s.items.size() == 1);
}

TEST_CASE("The env axis selects on the target's ABI environment") {
  constexpr parser::BuildFacts LINUX_GNU{
      .os = "linux", .arch = "x86_64", .env = "gnu", .freestanding = false};
  constexpr parser::BuildFacts LINUX_MUSL{
      .os = "linux", .arch = "x86_64", .env = "musl", .freestanding = false};
  Fixture f;
  ParseResult r =
      parse_with("#[when(target.env == \"gnu\")]\nfn x() -> i32 { ret 1 }\n",
                 LINUX_GNU, f);
  CHECK(r.items.size() == 1);
  Fixture g;
  ParseResult s =
      parse_with("#[when(target.env == \"gnu\")]\nfn x() -> i32 { ret 1 }\n",
                 LINUX_MUSL, g);
  CHECK(s.items.size() == 0);
}

TEST_CASE("An unknown environment value is refused with the known set") {
  Fixture f;
  ParseResult r = parse_with(
      "#[when(target.env == \"illumos\")]\nfn x() -> i32 { ret 1 }\n",
      LINUX_X86_64, f);
  (void)r;
  CHECK(tests::has_message(
      f.bag,
      "Unknown value `illumos` for `target.env`; the known "
      "values are gnu, musl, msvc, gnullvm, android, gnueabihf, "
      "musleabihf, p1, p2, sim, none, unknown"));
}

TEST_CASE("The width axis selects on the target's address width") {
  Fixture wide;
  ParseResult r =
      parse_with("#[when(target.width == 64)]\nfn x() -> i32 { ret 1 }\n",
                 LINUX_X86_64, wide);
  CHECK(r.items.size() == 1);
  Fixture narrow;
  ParseResult s =
      parse_with("#[when(target.width == 64)]\nfn x() -> i32 { ret 1 }\n",
                 WASI_WASM32, narrow);
  CHECK(s.items.size() == 0);
  Fixture narrow_arm;
  ParseResult t =
      parse_with("#[when(target.width == 32)]\nfn x() -> i32 { ret 1 }\n",
                 WASI_WASM32, narrow_arm);
  CHECK(t.items.size() == 1);
}

TEST_CASE("An unknown address width is refused with the known set") {
  Fixture f;
  ParseResult r =
      parse_with("#[when(target.width == 16)]\nfn x() -> i32 { ret 1 }\n",
                 LINUX_X86_64, f);
  (void)r;
  CHECK(tests::has_message(
      f.bag,
      "Unknown value `16` for `target.width`; the known values "
      "are 32, 64"));
}

TEST_CASE("A string compared to the address width is refused") {
  Fixture f;
  ParseResult r =
      parse_with("#[when(target.width == \"64\")]\nfn x() -> i32 { ret 1 }\n",
                 LINUX_X86_64, f);
  (void)r;
  CHECK(tests::has_message(
      f.bag,
      "`target.width` is an integer; compare it to one of the "
      "known values"));
}

TEST_CASE("The freestanding axis selects on the build flag") {
  Fixture host;
  ParseResult r =
      parse_with("#[when(target.freestanding)]\nfn x() -> i32 { ret 1 }\n",
                 LINUX_X86_64, host);
  CHECK(r.items.size() == 0);
  Fixture fs;
  ParseResult s =
      parse_with("#[when(target.freestanding)]\nfn x() -> i32 { ret 1 }\n",
                 LINUX_FREESTANDING, fs);
  CHECK(s.items.size() == 1);
  Fixture fs2;
  ParseResult t =
      parse_with("#[when(!target.freestanding)]\nfn x() -> i32 { ret 1 }\n",
                 LINUX_FREESTANDING, fs2);
  CHECK(t.items.size() == 0);
}

TEST_CASE("&& binds tighter than ||") {
  Fixture f;
  ParseResult r = parse_with(
      "#[when(target.os == \"linux\" || target.os == \"windows\" && "
      "target.arch == \"wasm32\")]\nfn x() -> i32 { ret 1 }\n",
      LINUX_X86_64, f);
  CHECK(r.items.size() == 1);
}

TEST_CASE("Parentheses group the operands they hold") {
  Fixture f;
  ParseResult r = parse_with(
      "#[when((target.os == \"linux\" || target.os == \"darwin\") && "
      "target.arch == \"wasm32\")]\nfn x() -> i32 { ret 1 }\n",
      LINUX_X86_64, f);
  CHECK(r.items.size() == 0);
}

TEST_CASE("! negates the operand it sits on") {
  Fixture f;
  ParseResult r = parse_with(
      "#[when(!(target.os == \"linux\"))]\nfn x() -> i32 { ret 1 }\n",
      LINUX_X86_64, f);
  CHECK(r.items.size() == 0);
  Fixture g;
  ParseResult s = parse_with(
      "#[when(!(target.os == \"linux\"))]\nfn x() -> i32 { ret 1 }\n",
      WINDOWS_X86_64, g);
  CHECK(s.items.size() == 1);
}

TEST_CASE("Multiple when attributes are conjunctive") {
  Fixture f;
  ParseResult r = parse_with(
      "#[when(target.os == \"linux\")]\n#[when(target.arch == "
      "\"aarch64\")]\nfn x() -> i32 { ret 1 }\n",
      LINUX_X86_64, f);
  CHECK(r.items.size() == 0);
  Fixture g;
  ParseResult s = parse_with(
      "#[when(target.os == \"linux\")]\n#[when(target.arch == "
      "\"aarch64\")]\nfn x() -> i32 { ret 1 }\n",
      LINUX_AARCH64, g);
  CHECK(s.items.size() == 1);
}

TEST_CASE("An unknown attribute is refused with guidance") {
  Fixture f;
  ParseResult r =
      parse_with("#[blorch(target.os == \"linux\")]\nfn x() -> i32 { ret 1 }\n",
                 LINUX_X86_64, f);
  (void)r;
  CHECK(
      tests::has_message(f.bag,
                         "Unknown attribute `blorch`; the known attributes are "
                         "`when`, `repr`, `layout`, `inline`, `test`, and "
                         "`allow`"));
}

TEST_CASE("Unknown attribute spellings suggest the closest known word") {
  struct Case {
    std::string_view source;
    std::string_view message;
    std::string_view replacement;
  };
  const Case cases[] = {
      {"#[whe(testing)]\nfn f() {}\n", "Unknown attribute `whe`", "when"},
      {"#[when(targt.os == \"linux\")]\nfn f() {}\n",
       "Unknown `target` argument `targt`", "target"},
      {"#[when(target.o == \"linux\")]\nfn f() {}\n",
       "Unknown `target` argument `o`", "os"},
      {"#[when(target.os == \"linx\")]\nfn f() {}\n",
       "Unknown value `linx` for `target.os`", "linux"},
      {"#[when(target.width == 33)]\nfn f() {}\n",
       "Unknown value `33` for `target.width`", "32"},
      {"#[inline(alwys)]\nfn f() {}\n", "Unknown inline setting `alwys`",
       "always"},
      {"#[layout(min_algn = 2)]\nstruct S { a: u8 }\n",
       "Unknown layout setting `min_algn`", "min_align"},
  };
  const auto suggests = [](const diag::DiagBag& bag,
                           std::string_view message_prefix,
                           std::string_view replacement) {
    bool found = false;
    bag.for_each([&](const diag::Diagnostic& d) {
      if (d.message.starts_with(message_prefix) && d.suggestion_count == 1 &&
          d.suggestions[0].edit_count == 1 &&
          d.suggestions[0].edits[0].replacement == replacement &&
          d.suggestions[0].message ==
              "did you mean `" + std::string(replacement) + "`?") {
        found = true;
      }
    });
    return found;
  };
  for (const Case& c : cases) {
    Fixture f;
    ParseResult r =
        parse_with(std::string(c.source) + "fn main() -> i32 { ret 0 }\n",
                   LINUX_X86_64, f);
    (void)r;
    INFO(std::string(c.message));
    CHECK(suggests(f.bag, c.message, c.replacement));
  }
  // A string literal's fix rewrites the text between its quotes, not
  // the quotes themselves.
  constexpr std::string_view SOURCE =
      "#[when(target.os == \"linx\")]\nfn f() {}\n";
  Fixture f;
  (void)parse_with(SOURCE, LINUX_X86_64, f);
  bool checked = false;
  f.bag.for_each([&](const diag::Diagnostic& d) {
    if (d.message.starts_with("Unknown value `linx`") &&
        d.suggestion_count == 1 && d.suggestions[0].edit_count == 1) {
      const diag::TextEdit& edit = d.suggestions[0].edits[0];
      CHECK(edit.span.offset == SOURCE.find("linx"));
      CHECK(edit.span.length == 4);
      checked = true;
    }
  });
  CHECK(checked);
}

TEST_CASE("An allow attribute carries its rules and reason to the item") {
  Fixture f;
  ParseResult r = parse_with(
      "#[allow(\"unused-variable\", \"unused-mut\", reason = \"kept\")]\n"
      "#[allow(\"bool-comparison\", reason = \"the repro\")]\n"
      "fn x() -> i32 { ret 1 }\n",
      LINUX_X86_64, f);
  CHECK(r.ok);
  CHECK(r.items.size() == 1);
  if (r.items.size() == 1) {
    const std::span<const ast::LintAllow> allows =
        f.ast.items[r.items[0]].lint_allows;
    CHECK(allows.size() == 3);
    if (allows.size() == 3) {
      CHECK(allows[0].rule == "unused-variable");
      CHECK(allows[0].reason == "kept");
      CHECK(allows[1].rule == "unused-mut");
      CHECK(allows[2].rule == "bool-comparison");
      CHECK(allows[2].reason == "the repro");
    }
  }
}

TEST_CASE("An allow attribute without a reason is refused") {
  Fixture f;
  ParseResult r =
      parse_with("#[allow(\"unused-variable\")]\nfn x() -> i32 { ret 1 }\n",
                 LINUX_X86_64, f);
  CHECK(!r.ok);
  CHECK(tests::has_message(
      f.bag, "`allow` requires a reason that says why the rule is silenced"));
}

TEST_CASE("An allow attribute with an empty reason is refused") {
  Fixture f;
  ParseResult r = parse_with(
      "#[allow(\"unused-variable\", reason = \"  \")]\nfn x() -> i32 { ret 1 "
      "}\n",
      LINUX_X86_64, f);
  CHECK(!r.ok);
  CHECK(tests::has_message(
      f.bag, "`allow` requires a reason that says why the rule is silenced"));
}

TEST_CASE("An allow attribute with a bare argument is refused") {
  Fixture f;
  ParseResult r = parse_with(
      "#[allow(unused-variable, reason = \"kept\")]\nfn x() -> i32 { ret 1 }\n",
      LINUX_X86_64, f);
  CHECK(!r.ok);
  CHECK(tests::has_message(
      f.bag, "`allow` takes rule-id strings and one `reason = \"...\"`"));
}

TEST_CASE("An allow attribute on a field is carried to the field") {
  Fixture f;
  ParseResult r = parse_with(
      "struct S {\n"
      "  #[allow(\"unused-field\", reason = \"read through the raw "
      "pointer\")]\n"
      "  n: i32,\n}\n",
      LINUX_X86_64, f);
  CHECK(r.ok);
  CHECK(r.items.size() == 1);
  if (r.items.size() == 1) {
    const ast::ItemStruct& declaration =
        f.ast.items[r.items[0]].payload.get<ast::ItemStruct>();
    CHECK(declaration.fields.size() == 1);
    if (declaration.fields.size() == 1) {
      CHECK(declaration.fields[0].lint_allows.size() == 1);
      if (declaration.fields[0].lint_allows.size() == 1) {
        CHECK(declaration.fields[0].lint_allows[0].rule == "unused-field");
      }
    }
  }
}

TEST_CASE("An unknown value for a known key is refused with the known set") {
  Fixture f;
  ParseResult r =
      parse_with("#[when(target.os == \"amigaos\")]\nfn x() -> i32 { ret 1 }\n",
                 LINUX_X86_64, f);
  (void)r;
  CHECK(tests::has_message(
      f.bag,
      "Unknown value `amigaos` for `target.os`; the known values "
      "are linux, darwin, windows, wasi, unknown"));
}

TEST_CASE("An unknown target key is refused with the known keys") {
  Fixture f;
  ParseResult r =
      parse_with("#[when(target.moon == \"linux\")]\nfn x() -> i32 { ret 1 }\n",
                 LINUX_X86_64, f);
  (void)r;
  CHECK(tests::has_message(
      f.bag,
      "Unknown `target` argument `moon`; the known arguments are "
      "`os`, `arch`, `env`, `width`, and `freestanding`"));
}

TEST_CASE("A non-boolean condition is refused") {
  Fixture f;
  ParseResult r = parse_with("#[when(\"linux\")]\nfn x() -> i32 { ret 1 }\n",
                             LINUX_X86_64, f);
  (void)r;
  CHECK(tests::has_message(f.bag, "`when` expects a boolean expression"));
}

TEST_CASE("An empty when() is refused") {
  Fixture f;
  ParseResult r =
      parse_with("#[when()]\nfn x() -> i32 { ret 1 }\n", LINUX_X86_64, f);
  (void)r;
  CHECK(f.bag.has_errors());
}

TEST_CASE("A method gate removes the method from the block") {
  Fixture f;
  ParseResult r = parse_with(
      "impl i32 {\n#[when(target.os == \"windows\")]\nfn m() -> i32 { ret 1 "
      "}\n#[when(target.os == \"linux\")]\nfn m() -> i32 { ret 2 }\n}\nfn "
      "main() -> i32 { ret 0 }\n",
      LINUX_X86_64, f);
  CHECK(r.ok);
  CHECK(r.items.size() == 2);
  CHECK(r.items[0].is_valid());
  if (!r.items[0].is_valid()) {
    return;
  }
  const ast::ItemNode& impl = f.ast.items[r.items[0]];
  CHECK(impl.kind == ast::ItemKind::Impl);
  const ast::ItemImpl& payload = impl.payload.get<ast::ItemImpl>();
  CHECK(payload.methods.size() == 1);
}

TEST_CASE("Two arms for one name do not collide") {
  Fixture f;
  ParseResult r = parse_with(
      "#[when(target.os == \"linux\")]\nfn x() -> i32 { ret 1 "
      "}\n#[when(target.os == \"windows\")]\nfn x() -> i32 { ret 2 }\nfn "
      "main() -> i32 { ret x() }\n",
      LINUX_X86_64, f);
  CHECK(r.ok);
  CHECK(r.items.size() == 2);
}
TEST_CASE("A repr(C) struct records the marker") {
  Fixture f;
  ParseResult r = parse_with(
      "#[repr(C)]\nstruct Pair { a: u8, b: i32 }\nfn main() -> i32 { ret 0 }\n",
      LINUX_X86_64, f);
  CHECK(r.ok);
  const ast::ItemNode& item = f.ast.items[r.items[0]];
  CHECK(item.repr_c);
}

TEST_CASE("An unknown repr is refused with the known repr named") {
  Fixture f;
  ParseResult r = parse_with(
      "#[repr(D)]\nstruct Pair { a: i32 }\nfn main() -> i32 { ret 0 }\n",
      LINUX_X86_64, f);
  (void)r;
  CHECK(tests::has_message(f.bag, "Unknown repr `D`; the known repr is `C`"));
}

TEST_CASE("repr(C) on a function is refused") {
  Fixture f;
  ParseResult r =
      parse_with("#[repr(C)]\nfn main() -> i32 { ret 0 }\n", LINUX_X86_64, f);
  (void)r;
  CHECK(tests::has_message(f.bag, "`repr(C)` applies to structs"));
}

TEST_CASE("repr(C) on a struct with no fields is refused") {
  Fixture f;
  ParseResult r =
      parse_with("#[repr(C)]\nstruct Empty {}\nfn main() -> i32 { ret 0 }\n",
                 LINUX_X86_64, f);
  (void)r;
  CHECK(tests::has_message(
      f.bag, "`repr(C)` does not apply to a struct with no fields"));
}

TEST_CASE("repr(C) and a measuring gate conjunct on one item") {
  Fixture f;
  ParseResult r = parse_with(
      "#[repr(C)]\n#[when(target.os == \"linux\")]\nstruct Pair { a: u8, b: "
      "i32 }\nfn main() -> i32 { ret 0 }\n",
      LINUX_X86_64, f);
  CHECK(r.ok);
  const ast::ItemNode& item = f.ast.items[r.items[0]];
  CHECK(item.repr_c);
  CHECK(!item.when_false);
}
TEST_CASE("The testing fact keeps and drops a gated test function") {
  constexpr std::string_view SOURCE =
      "#[when(testing)]\n#[test] fn kept() {\n}\n"
      "#[when(!testing)]\n#[test] fn dropped() {\n}\n";
  parser::BuildFacts testing = LINUX_X86_64;
  testing.testing = true;
  Fixture in_test;
  const ParseResult kept = parse_with(SOURCE, testing, in_test);
  CHECK(kept.ok);
  CHECK(kept.items.size() == 1);
  CHECK(in_test.ast.items[kept.items[0]].payload.get<ast::ItemFn>().name.name ==
        "kept");

  Fixture in_build;
  const ParseResult dropped = parse_with(SOURCE, LINUX_X86_64, in_build);
  CHECK(dropped.ok);
  CHECK(dropped.items.size() == 1);
  CHECK(in_build.ast.items[dropped.items[0]]
            .payload.get<ast::ItemFn>()
            .name.name == "dropped");
}

TEST_CASE("A boolean target compared to a string literal is named as boolean") {
  Fixture f;
  ParseResult r = parse_with(
      "#[when(target.freestanding == \"true\")]\nfn x() -> i32 { ret 1 }\n",
      LINUX_X86_64, f);
  (void)r;
  CHECK(tests::has_message(
      f.bag,
      "`target.freestanding` is a boolean; compare it to `true` or `false`"));
}

TEST_CASE("The testing fact compared to a string literal is named as testing") {
  Fixture f;
  ParseResult r =
      parse_with("#[when(testing == \"yes\")]\nfn x() -> i32 { ret 1 }\n",
                 LINUX_X86_64, f);
  (void)r;
  CHECK(tests::has_message(
      f.bag, "`testing` is a boolean; compare it to `true` or `false`"));
}

TEST_CASE("A string target compared to a boolean literal is named as string") {
  Fixture f;
  ParseResult r = parse_with(
      "#[when(target.os == true)]\nfn x() -> i32 { ret 1 }\n", LINUX_X86_64, f);
  (void)r;
  CHECK(tests::has_message(
      f.bag, "`target.os` is a string; compare it to one of the known values"));
}
TEST_CASE("The wasi os value is a recognized arm") {
  constexpr parser::BuildFacts WASI{
      .os = "wasi", .arch = "wasm32", .freestanding = false};
  Fixture f;
  ParseResult r = parse_with(
      "#[when(target.os == \"wasi\")]\nfn x() -> i32 { ret 1 }\n", WASI, f);
  CHECK(r.ok);
  CHECK(r.items.size() == 1);
}

TEST_CASE("A layout attribute records its settings") {
  Fixture f;
  ParseResult r = parse_with(
      "#[layout(min_align = 16, max_align = 16)]\n"
      "struct Wide { x: u8 }\n"
      "#[layout(tag_size = 1)]\n"
      "enum Flag { Off, On }\n"
      "fn main() -> i32 { ret 0 }\n",
      LINUX_X86_64, f);
  CHECK(r.ok);
  CHECK(r.items.size() >= 2);
  const ast::ItemNode& wide = f.ast.items[r.items[0]];
  const ast::ItemNode& flag = f.ast.items[r.items[1]];
  CHECK(wide.payload.get<ast::ItemStruct>().layout.min_align == 16);
  CHECK(wide.payload.get<ast::ItemStruct>().layout.max_align == 16);
  CHECK(flag.payload.get<ast::ItemEnum>().layout.tag_size == 1);
}

TEST_CASE("A field layout attribute records its setting") {
  Fixture f;
  ParseResult r = parse_with(
      "struct Packed {\n"
      "  a: u8,\n"
      "  #[layout(max_align = 1)] tail: [u16; 0],\n"
      "}\n"
      "fn main() -> i32 { ret 0 }\n",
      LINUX_X86_64, f);
  CHECK(r.ok);
  CHECK(r.items.size() >= 1);
  const auto& fields =
      f.ast.items[r.items[0]].payload.get<ast::ItemStruct>().fields;
  CHECK(fields.size() == 2);
  CHECK(fields[1].layout.max_align == 1);
}

TEST_CASE("Layout settings are validated") {
  struct Case {
    std::string_view source;
    std::string_view message;
  };
  const Case cases[] = {
      {"#[layout(nope = 2)]\nstruct S { a: u8 }\n",
       "Unknown layout setting `nope`; the known settings are `min_align`, "
       "`max_align`, and `tag_size`"},
      {"#[layout(min_align = 3)]\nstruct S { a: u8 }\n",
       "A layout size must be a power of two"},
      {"#[layout(tag_size = 0)]\nenum E { A, B }\n",
       "A layout size must be a power of two"},
      {"#[layout(tag_size = 3)]\nenum E { A, B }\n",
       "A layout size must be a power of two"},
      {"#[layout(tag_size = 16)]\nenum E { A, B }\n",
       "`tag_size` must be 1, 2, 4, or 8"},
      {"#[layout(tag_size = 1)]\nstruct S { a: u8 }\n",
       "`tag_size` applies to enums"},
      {"#[layout(min_align = 16, max_align = 1)]\nstruct S { a: u8 }\n",
       "`min_align` cannot exceed `max_align`"},
  };
  for (const Case& c : cases) {
    Fixture f;
    ParseResult r =
        parse_with(std::string(c.source) + "fn main() -> i32 { ret 0 }\n",
                   LINUX_X86_64, f);
    (void)r;
    CHECK(tests::has_message(f.bag, c.message));
  }
}

TEST_CASE("Layout values and targets are validated") {
  struct Case {
    std::string_view source;
    std::string_view message;
  };
  const Case cases[] = {
      {"#[layout(tag_size = 8)]\nenum E { A, B }\n", ""},
      {"#[layout(min_align = 32)]\nstruct S { a: u8 }\n",
       "An alignment must be a power of two from 1 to 16"},
      {"#[layout(min_align = 8)]\nfn f() {}\n",
       "Layout settings apply to structs and enums"},
      {"struct S { #[when(false)] a: u8 }\n",
       "Attribute `when` does not apply to a field"},
      {"#[layout(min_align = 256)]\nstruct S { a: u8 }\n",
       "An alignment must be a power of two from 1 to 16"},
      {"#[layout(min_align = 0)]\nstruct S { a: u8 }\n",
       "A layout size must be a power of two"},
  };
  for (const Case& c : cases) {
    Fixture f;
    ParseResult r =
        parse_with(std::string(c.source) + "fn main() -> i32 { ret 0 }\n",
                   LINUX_X86_64, f);
    if (c.message.empty()) {
      CHECK(r.ok);
      CHECK(!f.bag.has_errors());
    } else {
      (void)r;
      CHECK(tests::has_message(f.bag, c.message));
    }
  }
}

TEST_CASE("An inline attribute records its setting") {
  struct Case {
    std::string_view spelling;
    ast::InlineKind kind;
  };
  const Case cases[] = {
      {"always", ast::InlineKind::Always},
      {"hint", ast::InlineKind::Hint},
      {"never", ast::InlineKind::Never},
  };
  for (const Case& c : cases) {
    Fixture f;
    const std::string source =
        "#[inline(" + std::string(c.spelling) + ")]\n" +
        "fn f() -> i32 { ret 1 }\nfn main() -> i32 { ret 0 }\n";
    ParseResult r = parse_with(source, LINUX_X86_64, f);
    CHECK(r.ok);
    if (r.items.empty()) {
      continue;
    }
    const ast::ItemFn& fn = f.ast.items[r.items[0]].payload.get<ast::ItemFn>();
    CHECK(fn.inline_kind == c.kind);
  }
}

TEST_CASE("An inline attribute is refused where it cannot apply") {
  struct Case {
    std::string_view source;
    std::string_view message;
  };
  const Case cases[] = {
      {"#[inline(nope)]\nfn f() {}\n",
       "Unknown inline setting `nope`; the known settings are `always`, "
       "`hint`, and `never`"},
      {"#[inline(hint)]\nstruct S { a: u8 }\n",
       "Inline settings apply to functions and methods"},
      {"#[inline(always)]\ncomp fn f() -> i32 { ret 1 }\n",
       "Inline settings apply to functions and methods"},
  };
  for (const Case& c : cases) {
    Fixture f;
    ParseResult r =
        parse_with(std::string(c.source) + "fn main() -> i32 { ret 0 }\n",
                   LINUX_X86_64, f);
    (void)r;
    CHECK(tests::has_message(f.bag, c.message));
  }
}

TEST_CASE("Every spelling of a host triple resolves its gate facts") {
  // The arm64 macOS host triple is spelled `arm64-apple-darwin` where
  // the table knows `aarch64-apple-darwin`; both must answer darwin/aarch64
  // or every `when(target.os == "darwin")` item on that host drops.
  const std::string_view spellings[] = {
      "aarch64-apple-darwin", "arm64-apple-darwin", "x86_64-apple-darwin"};
  for (const std::string_view triple : spellings) {
    const parser::BuildFacts facts =
        parser::build_facts(triple, 64, false, false);
    CHECK(facts.os == "darwin");
    const std::string_view arch =
        triple.starts_with("x86_64") ? "x86_64" : "aarch64";
    CHECK(facts.arch == arch);
  }
}

TEST_CASE("A has gate reads the feature set the build declares") {
  constexpr std::string_view FEATURES[] = {"avx2", "fma"};
  const parser::BuildFacts facts = parser::build_facts(
      "x86_64-unknown-linux-gnu", 64, false, false, FEATURES);
  Fixture f;
  ParseResult r = parse_with(
      "#[when(target.has(\"avx2\"))]\nfn x() -> i32 { ret 1 }\n", facts, f);
  CHECK(r.ok);
  CHECK(r.items.size() == 1);
  Fixture g;
  ParseResult s = parse_with(
      "#[when(target.has(\"sve\"))]\nfn x() -> i32 { ret 1 }\n", facts, g);
  CHECK(s.ok);
  CHECK(s.items.size() == 0);
  // The operators compose the way every gate's do.
  Fixture h;
  ParseResult t = parse_with(
      "#[when(target.has(\"avx2\") && target.has(\"fma\"))]\nfn x() -> i32 { "
      "ret 1 }\n",
      facts, h);
  CHECK(t.items.size() == 1);
  Fixture i;
  ParseResult u = parse_with(
      "#[when(target.has(\"avx2\") && target.has(\"sve\"))]\nfn x() -> i32 { "
      "ret 1 }\n",
      facts, i);
  CHECK(u.items.size() == 0);
}

TEST_CASE("A has gate refuses a feature the table does not spell") {
  Fixture f;
  ParseResult r =
      parse_with("#[when(target.has(\"avx512\"))]\nfn x() -> i32 { ret 1 }\n",
                 LINUX_X86_64, f);
  CHECK(!r.ok);
  CHECK(tests::has_message(
      f.bag,
      "Unknown value `avx512` for `target.feature`; the known values "
      "are sse2, avx, avx2, fma, neon, sve"));
}

TEST_CASE("A has gate requires a string argument") {
  Fixture f;
  ParseResult r = parse_with(
      "#[when(target.has(avx2))]\nfn x() -> i32 { ret 1 }\n", LINUX_X86_64, f);
  CHECK(!r.ok);
  Fixture g;
  ParseResult s = parse_with("#[when(target.has)]\nfn x() -> i32 { ret 1 }\n",
                             LINUX_X86_64, g);
  CHECK(!s.ok);
}

TEST_CASE("A profile gate selects on the opt level") {
  constexpr parser::BuildFacts RELEASE{.os = "linux",
                                       .arch = "x86_64",
                                       .freestanding = false,
                                       .profile = {.opt_level = "o2",
                                                   .overflow_checks = false,
                                                   .debug_info = "off",
                                                   .on_panic = "backtrace",
                                                   .asserts = false}};
  Fixture f;
  ParseResult r = parse_with(
      "#[when(profile.opt_level == \"o2\")]\nfn x() -> i32 { ret 1 }\n",
      RELEASE, f);
  CHECK(r.ok);
  CHECK(r.items.size() == 1);
  Fixture g;
  ParseResult s = parse_with(
      "#[when(profile.opt_level == \"o3\")]\nfn x() -> i32 { ret 1 }\n",
      RELEASE, g);
  CHECK(s.items.size() == 0);
}

TEST_CASE("A profile gate reads the switch and enum keys") {
  constexpr parser::BuildFacts RELEASE{.os = "linux",
                                       .arch = "x86_64",
                                       .freestanding = false,
                                       .profile = {.opt_level = "o2",
                                                   .overflow_checks = false,
                                                   .debug_info = "off",
                                                   .on_panic = "backtrace",
                                                   .asserts = false}};
  Fixture f;
  ParseResult r = parse_with(
      "#[when(!profile.overflow_checks && !profile.asserts && "
      "profile.on_panic == \"backtrace\" && profile.debug_info == \"off\")]\n"
      "fn x() -> i32 { ret 1 }\n",
      RELEASE, f);
  CHECK(r.ok);
  CHECK(r.items.size() == 1);
  Fixture g;
  ParseResult s = parse_with(
      "#[when(profile.asserts)]\nfn x() -> i32 { ret 1 }\n", LINUX_X86_64, g);
  CHECK(s.items.size() == 1);
}

TEST_CASE("A profile gate rejects an unknown key") {
  Fixture f;
  ParseResult r = parse_with(
      "#[when(profile.opt_levl == \"o2\")]\nfn x() -> i32 { ret 1 }\n",
      LINUX_X86_64, f);
  CHECK(!r.ok);
  CHECK(tests::has_message(
      f.bag,
      "Unknown `profile` argument `opt_levl`; the known arguments are "
      "`opt_level`, `overflow_checks`, `debug_info`, `on_panic`, and "
      "`asserts`"));
}

TEST_CASE("A profile gate rejects an unknown opt level") {
  Fixture f;
  ParseResult r = parse_with(
      "#[when(profile.opt_level == \"o9\")]\nfn x() -> i32 { ret 1 }\n",
      LINUX_X86_64, f);
  CHECK(!r.ok);
  CHECK(tests::has_message(
      f.bag,
      "Unknown value `o9` for `profile.opt_level`; the known values "
      "are o0, o1, o2, o3, os, oz"));
}

TEST_CASE("A profile switch compared to a string names its kind") {
  Fixture f;
  ParseResult r = parse_with(
      "#[when(profile.asserts == \"on\")]\nfn x() -> i32 { ret 1 }\n",
      LINUX_X86_64, f);
  CHECK(!r.ok);
  CHECK(tests::has_message(
      f.bag,
      "`profile.asserts` is a boolean; compare it to `true` or `false`"));
}
