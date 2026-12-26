// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "fmt/formatter.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "doctest/doctest.h"
#include "fpag/base/numeric.h"

namespace alcy_fmt {
namespace {

// One pass with the default configuration, which is what the tool passes.
std::string once(std::string_view source) {
  return alcy_fmt::format(source, default_format_config());
}

// One pass with an injected width, which is what a host does.
std::string once_at(std::string_view source, usize line_length) {
  FormatConfig config;
  config.line_length = line_length;
  return alcy_fmt::format(source, config);
}

// The property the formatter is built around: a second pass changes
// nothing.
bool idempotent(std::string_view source, const FormatConfig& config) {
  const std::string first = alcy_fmt::format(source, config);
  const std::string second = alcy_fmt::format(first, config);
  if (first != second) {
    return false;
  }
  return true;
}

bool idempotent_default(std::string_view source) {
  return idempotent(source, default_format_config());
}

// A batch of inputs, each of which must format without crashing, must be
// idempotent, and must never end in anything but a single newline.
void check_corpus(std::string_view label, std::vector<std::string> sources) {
  for (std::string& source : sources) {
    const std::string formatted = once(source);
    INFO(label, " input: ", source);
    CHECK(idempotent_default(source));
    if (!formatted.empty()) {
      CHECK(formatted.back() == '\n');
    }
    if (formatted.size() >= 2) {
      CHECK(formatted[formatted.size() - 2] != '\n');
    }
  }
}

}  // namespace

TEST_CASE("A call on a generic split across lines keeps its chain") {
  // A `>` at the end of a line used to flush the chunk even when the
  // closing bracket of the call it opened sat between it and the line
  // break. The break then landed inside one expression statement, the
  // continuation line re-read as a fresh statement, and the pass over
  // the layout emitted a separator that does not parse.
  const std::string source =
      "fn main() -> i32 {\n"
      "  x := scan.next::<usize>().or_panic(\"n\")\n"
      "  ret 0\n"
      "}\n";
  FormatConfig narrow;
  narrow.line_length = 24;
  narrow.indent_width = 1;
  CHECK(idempotent(source, narrow));
}

TEST_CASE("A trailing comma holds the list it ends broken") {
  // The comma is the writer's decision: it says the list reads
  // vertically, whatever the width would have done with it.
  const std::string formatted = once(
      "fn main() -> i32 {\n"
      "  p := P { a: 1, b: 2, }\n"
      "  ret 0\n"
      "}\n");
  CHECK(formatted ==
        "fn main() -> i32 {\n"
        "  p :=\n"
        "    P {\n"
        "      a: 1,\n"
        "      b: 2,\n"
        "    }\n"
        "  ret 0\n"
        "}\n");
  CHECK(idempotent_default(formatted));
}

TEST_CASE("A flat list carries no trailing comma") {
  const std::string formatted = once(
      "fn main() -> i32 {\n"
      "  p := P { a: 1, b: 2 }\n"
      "  ret 0\n"
      "}\n");
  CHECK(formatted ==
        "fn main() -> i32 {\n"
        "  p := P { a: 1, b: 2 }\n"
        "  ret 0\n"
        "}\n");
}

TEST_CASE("A one-element tuple keeps the comma that is its syntax") {
  // The tuple's comma is not a layout request; the list of one reads
  // as it was written.
  const std::string formatted =
      once("fn main() -> i32 {\n  t := (x,)\n  ret 0\n}\n");
  CHECK(formatted == "fn main() -> i32 {\n  t := (x,)\n  ret 0\n}\n");
  CHECK(idempotent_default(formatted));
}

TEST_CASE("The default configuration is a plain value") {
  const FormatConfig config = default_format_config();
  CHECK(config.line_length == 100);
  CHECK(config.indent_width == 2);
}

TEST_CASE("Empty and blank input formats to empty output") {
  CHECK(once("").empty());
  CHECK(once("   \t\r\n ").empty());
  CHECK(once("// just a comment\n") == "// just a comment\n");
}

TEST_CASE("A function lays out on one header line and an indented body") {
  const std::string out = once("fn   main ( ) { ret 0 }");
  CHECK(out == "fn main() {\n  ret 0\n}\n");
}

TEST_CASE("Statement separators become one statement per line") {
  const std::string out = once("fn f() { a := 1; b := 2 }");
  CHECK(out == "fn f() {\n  a := 1\n  b := 2\n}\n");
}

TEST_CASE("Line breaks inside brackets do not end statements") {
  const std::string out = once("fn f() { g(1,\n\n2) }");
  CHECK(out == "fn f() {\n  g(1, 2)\n}\n");
}

TEST_CASE("Comments survive in their own positions") {
  const std::string out = once(
      "fn f() {\n"
      "  // leading\n"
      "  a := 1 // trailing\n"
      "  /* block */\n"
      "  b := 2\n"
      "}\n");
  CHECK(out ==
        "fn f() {\n"
        "  // leading\n"
        "  a := 1 // trailing\n"
        "  /* block */\n"
        "  b := 2\n"
        "}\n");
}

TEST_CASE("Generic brackets stay tight and keep their space before a brace") {
  CHECK(once("fn alloc<T>(count: usize) -> Vec<T> { ret 0 }") ==
        "fn alloc<T>(count: usize) -> Vec<T> {\n  ret 0\n}\n");
  CHECK(once("fn f() { ret Vec::<String>::new() }") ==
        "fn f() {\n  ret Vec::<String>::new()\n}\n");
  CHECK(once("fn f() { ret Point::<i32> { x: 1 } }") ==
        "fn f() {\n  ret Point::<i32> { x: 1 }\n}\n");
  CHECK(once("fn f() { ret Point::<i32>{x: 1} }") ==
        "fn f() {\n  ret Point::<i32> { x: 1 }\n}\n");
}

TEST_CASE("Spec and extern members drop semicolons the newline replaces") {
  const std::string spec =
      once("spec Show {\n  fn show(self: &Self) -> str;\n}\n");
  CHECK(spec == "spec Show {\n  fn show(self: &Self) -> str\n}\n");
  CHECK(idempotent_default("spec Show {\n  fn show(self: &Self) -> str;\n}\n"));

  const std::string external =
      once("extern \"C\" {\n  fn abs(x: i32) -> i32;\n}\n");
  CHECK(external == "extern \"C\" {\n  fn abs(x: i32) -> i32\n}\n");

  // A member closing in a greater-than keeps its semicolon while
  // another member follows, and drops it as the last member.
  CHECK(once("spec S {\n"
             "  fn a(self: &Self) -> Option<i32>;\n"
             "  fn b(self: &Self) -> Option<i32>;\n"
             "}\n") ==
        "spec S {\n"
        "  fn a(self: &Self) -> Option<i32>;\n"
        "\n"
        "  fn b(self: &Self) -> Option<i32>\n"
        "}\n");
  CHECK(
      idempotent_default("spec S {\n"
                         "  fn a(self: &Self) -> Option<i32>;\n"
                         "  fn b(self: &Self) -> Option<i32>;\n"
                         "}\n"));
}

TEST_CASE("A signature closing in a greater-than keeps its semicolon") {
  const std::string intrinsic = once(
      "pub unsafe intrinsic fn alloc<T>(count: usize) -> "
      "&mut MaybeUninit<T>;\n"
      "fn main() {}\n");
  CHECK(intrinsic ==
        "pub unsafe intrinsic fn alloc<T>(count: usize) -> "
        "&mut MaybeUninit<T>;\n"
        "\n"
        "fn main() {}\n");
  CHECK(
      idempotent_default("pub unsafe intrinsic fn alloc<T>(count: usize) -> "
                         "&mut MaybeUninit<T>;\n"
                         "fn main() {}\n"));
  // At the end of the file nothing follows for the semicolon to
  // separate, so it drops like any other.
  CHECK(once("pub intrinsic fn f(x: i32) -> Option<i32>;\n") ==
        "pub intrinsic fn f(x: i32) -> Option<i32>\n");
}

TEST_CASE("Spelled-out semicolons drop where the newline separates") {
  // The last statement of a body reads the same with or without one:
  // a trailing semicolon is a no-op separator.
  CHECK(once("fn f() { add(1, 2); }") == "fn f() {\n  add(1, 2)\n}\n");
  CHECK(once("use a::b;\n") == "use a::b\n");
  CHECK(once("fn f() { g(1); g(2); }") == "fn f() {\n  g(1)\n  g(2)\n}\n");
  // A use is ended by the newline whether the source spelled the
  // semicolon or left it to the break.
  CHECK(once("use a::b\n") == "use a::b\n");
  CHECK(once("pub use a::b;\n") == "pub use a::b\n");
  // A run the lexer does not end a statement after keeps its
  // semicolon while another line follows; a cast to char ends one,
  // so its semicolon drops like any other.
  CHECK(once("fn f() { x := 1 as Option<i32>; y := 2 }\n") ==
        "fn f() {\n  x := 1 as Option<i32>;\n  y := 2\n}\n");
  CHECK(once("fn f() { x := 1 as char; y := 2 }\n") ==
        "fn f() {\n  x := 1 as char\n  y := 2\n}\n");
  CHECK(idempotent_default("fn f() { x := 1 as Option<i32>; y := 2 }\n"));
}

TEST_CASE("A line ending in a closing greater-than splits the statement") {
  // The lexer does not insert a semicolon after `>`, so the break is
  // the only thing that tells the statements apart: gluing them puts
  // `ret` right after the type arguments and the source stops parsing.
  CHECK(once("fn f() {\n  g := add::<i32>\n  ret g(1i32)\n}\n") ==
        "fn f() {\n  g := add::<i32>\n  ret g(1i32)\n}\n");
  CHECK(once("fn f(a: i32, b: i32, c: i32) -> bool {\n"
             "  ok := a >\n"
             "  b + c\n"
             "  ret ok\n"
             "}\n") ==
        "fn f(a: i32, b: i32, c: i32) -> bool {\n"
        "  ok := a >\n"
        "  b + c\n"
        "  ret ok\n"
        "}\n");
  // A semicolon the source wrote stays: it is what the parser reads.
  CHECK(once("fn f() {\n  g := add::<i32>;\n  ret g(1i32)\n}\n") ==
        "fn f() {\n  g := add::<i32>;\n  ret g(1i32)\n}\n");
  CHECK(idempotent_default("fn f() {\n  g := add::<i32>\n  ret g(1i32)\n}\n"));
}

TEST_CASE("A block arm after a match arm keeps its block") {
  // The inner match is a complete expression, so the arm that holds it
  // takes a comma; the next arm is a block and takes none. Before the
  // fix, the inner match left the match flag set and the block arm
  // inherited a comma it did not get to keep.
  CHECK(once("fn f(x: i32, y: i32) -> i32 {\n"
             "  match y {\n"
             "    1 => match x {\n"
             "      1 => { ret 10 }\n"
             "      _ => { ret 11 }\n"
             "    },\n"
             "    2 => { ret 20 }\n"
             "  }\n"
             "}\n") ==
        "fn f(x: i32, y: i32) -> i32 {\n"
        "  match y {\n"
        "    1 => match x {\n"
        "      1 => {\n"
        "        ret 10\n"
        "      }\n"
        "      _ => {\n"
        "        ret 11\n"
        "      }\n"
        "    },\n"
        "    2 => {\n"
        "      ret 20\n"
        "    }\n"
        "  }\n"
        "}\n");
}

TEST_CASE("An if condition with a trailing unsafe block keeps its body") {
  // The unsafe block closes inside the condition; the if's own brace
  // still belongs to the if, not to the unsafe expression.
  CHECK(once("fn f(b: &mut [u8]) -> i32 {\n"
             "  if unsafe { *b.as_ptr() } != 7 {\n"
             "    ret 5\n"
             "  }\n"
             "  ret 0\n"
             "}\n") ==
        "fn f(b: &mut [u8]) -> i32 {\n"
        "  if unsafe { *b.as_ptr() } != 7 {\n"
        "    ret 5\n"
        "  }\n"
        "  ret 0\n"
        "}\n");
}

TEST_CASE("Doc comments stay attached to the item that follows") {
  const std::string out = once("/// One.\n/// Two.\nfn f() {}");
  CHECK(out == "/// One.\n/// Two.\nfn f() {}\n");
}

TEST_CASE("An attribute keeps to its own line above the item") {
  // The attribute always takes the line above the item: the item never
  // shares it, and each attribute of a run takes a line of its own.
  CHECK(once("#[test] fn a() {}") == "#[test]\nfn a() {}\n");
  CHECK(once("#[when(testing)] #[test] fn a() {}") ==
        "#[when(testing)]\n#[test]\nfn a() {}\n");
  CHECK(once("#[repr(C)] pub struct S {\n  x: i32,\n}") ==
        "#[repr(C)]\npub struct S {\n  x: i32,\n}\n");
  CHECK(idempotent_default("#[when(testing)]\n#[test]\nfn a() {}\n"));
}

TEST_CASE(
    "An attribute that opens a conditional group stays on its header line") {
  // The group is the attribute's item: the gate glues to the brace the
  // way it does in the source, and the blank line after the group is
  // preserved as usual.
  const std::string group =
      "#[when(testing)] {\n"
      "  #[test]\n"
      "  fn a() {}\n"
      "\n"
      "  #[test]\n"
      "  fn b() {}\n"
      "}\n";
  CHECK(once(group) == group);
  CHECK(idempotent_default(group));
  // A gate already written on its own line joins the brace instead of
  // leaving the brace alone on the next line.
  CHECK(once("#[when(testing)]\n{\n}\n") == "#[when(testing)] {\n}\n");
}

TEST_CASE("A blank line after an item with an attribute stays") {
  const std::string layout =
      "#[repr(C)]\n"
      "struct S {\n"
      "  x: i32,\n"
      "}\n"
      "\n"
      "fn f() {}\n";
  CHECK(once(layout) == layout);
  CHECK(idempotent_default(layout));
}

TEST_CASE("A field layout attribute sits on the line above its field") {
  const std::string out =
      once("struct S {\n  #[layout(max_align = 1)] tail: [u16; 0],\n}");
  CHECK(out ==
        "struct S {\n"
        "  #[layout(max_align = 1)]\n"
        "  tail: [u16; 0],\n"
        "}\n");
  CHECK(idempotent_default(out));
}

TEST_CASE("An attribute on its own line still glues to its item") {
  const std::string source =
      "#[when(testing)]\n"
      "fn a() {}\n";
  CHECK(once(source) == source);
}

TEST_CASE("An allow attribute keeps its own line and its spacing") {
  const std::string source =
      "#[allow(\"unused-variable\", reason = \"kept\")]\n"
      "fn a() {}\n";
  CHECK(once(source) == source);
  CHECK(idempotent_default(source));
  // A tight spelling opens to the canonical one, the way an operator
  // gains its spaces.
  CHECK(once("#[allow(\"unused-variable\", reason=\"kept\")]\nfn a() {}\n") ==
        source);

  const std::string field =
      "struct S {\n"
      "  #[allow(\"unused-field\", reason = \"read through the raw "
      "pointer\")]\n"
      "  n: i32,\n"
      "}\n";
  CHECK(once(field) == field);
  CHECK(idempotent_default(field));
}

TEST_CASE("An unsafe block reads like the value it wraps") {
  // The opt-in block is an expression, so one statement that fits stays
  // on the line; a body of statements takes the lines.
  CHECK(once("fn f() { ret unsafe { alloc::<u8>(0) } }") ==
        "fn f() {\n  ret unsafe { alloc::<u8>(0) }\n}\n");
  CHECK(once("fn f() {\n"
             "  ret unsafe {\n"
             "    g(1)\n"
             "    h(2)\n"
             "  }\n"
             "}\n") ==
        "fn f() {\n"
        "  ret unsafe {\n"
        "    g(1)\n"
        "    h(2)\n"
        "  }\n"
        "}\n");
  CHECK(idempotent_default("fn f() { ret unsafe { alloc::<u8>(0) } }"));
  // A spelled-out semicolon inside drops like any other: the block
  // reads the same either way.
  CHECK(once("fn f() { _ := unsafe { g(1); } }") ==
        "fn f() {\n  _ := unsafe { g(1) }\n}\n");
  // A comment that ends its line keeps the block off the one-line form.
  const std::string commented = once(
      "fn f() {\n"
      "  ret unsafe { g(1) // why\n"
      "  }\n"
      "}\n");
  CHECK(commented ==
        "fn f() {\n"
        "  ret unsafe {\n"
        "    g(1) // why\n"
        "  }\n"
        "}\n");
}

TEST_CASE("Control-flow bodies take a line each however short") {
  CHECK(once("fn f(x: bool) { if x { ret 1 } else { ret 2 } }") ==
        "fn f(x: bool) {\n"
        "  if x {\n"
        "    ret 1\n"
        "  } else {\n"
        "    ret 2\n"
        "  }\n"
        "}\n");
  CHECK(once("struct Point { x: i32, y: i32 }") ==
        "struct Point {\n"
        "  x: i32,\n"
        "  y: i32,\n"
        "}\n");
  CHECK(once("fn f(x: i32) { match x { 1 => 2, _ => 3 } }") ==
        "fn f(x: i32) {\n"
        "  match x {\n"
        "    1 => 2,\n"
        "    _ => 3,\n"
        "  }\n"
        "}\n");
}

TEST_CASE("Blank lines between statements are kept to one") {
  const std::string out = once("fn f() { a := 1\n\n\n\n b := 2 }");
  CHECK(out == "fn f() {\n  a := 1\n\n  b := 2\n}\n");
}

TEST_CASE("A long argument list wraps and gains a trailing comma") {
  const std::string out =
      once_at("fn f() { g(some_argument, another_argument, third) }", 24);
  CHECK(out ==
        "fn f() {\n  g(\n    some_argument,\n    another_argument,\n"
        "    third,\n  )\n}\n");
}

TEST_CASE("An injected width decides whether a call wraps") {
  const std::string source = "fn f() { g(first, second) }";
  CHECK(once_at(source, 100) == "fn f() {\n  g(first, second)\n}\n");
  CHECK(once_at(source, 16) ==
        "fn f() {\n  g(\n    first,\n    second,\n"
        "  )\n}\n");
}

TEST_CASE("Struct literals stay inline when they fit") {
  const std::string out = once("fn f() { ret Point { x: 1, y: 2 } }");
  CHECK(out == "fn f() {\n  ret Point { x: 1, y: 2 }\n}\n");
}

TEST_CASE("Struct declarations put one field per line with trailing commas") {
  const std::string out = once("struct Point { x: i32, y: i32 }");
  CHECK(out == "struct Point {\n  x: i32,\n  y: i32,\n}\n");
}

TEST_CASE("Match arms each get their own line") {
  const std::string out = once(
      "fn f(x: i32) -> i32 {\n"
      "  match x { 1 => 2, _ => 3 }\n"
      "}\n");
  CHECK(out ==
        "fn f(x: i32) -> i32 {\n"
        "  match x {\n"
        "    1 => 2,\n"
        "    _ => 3,\n"
        "  }\n"
        "}\n");
  // A semicolon between arms normalizes to the comma every other
  // arm takes.
  CHECK(once("fn f(x: i32) -> i32 {\n"
             "  match x { 1 => 2; _ => 3 }\n"
             "}\n") ==
        "fn f(x: i32) -> i32 {\n"
        "  match x {\n"
        "    1 => 2,\n"
        "    _ => 3,\n"
        "  }\n"
        "}\n");
}

TEST_CASE("An if chain keeps its blocks on the header lines") {
  const std::string out = once("fn f(x: i32) { if x { g() } else { h() } }");
  CHECK(out ==
        "fn f(x: i32) {\n"
        "  if x {\n"
        "    g()\n"
        "  } else {\n"
        "    h()\n"
        "  }\n"
        "}\n");
}

TEST_CASE("A wide variety of inputs is idempotent and error tolerant") {
  check_corpus("valid", {
                            "use a::b;\n",
                            "static X: [u8; 4] := [0, 0, 0, 0]\n",
                            "enum E { A, B(i32) }\n",
                            "impl Foo {\n  fn a(&self) {}\n  fn b() {}\n}\n",
                            "spec S {\n  fn m(&self) -> i32;\n}\n",
                            "const N: usize := 4\n",
                            "fn f(x: &mut Vec<u8>) -> Option<(i32, i32)> { "
                            "Option::Some((1, 2)) }\n",
                            "fn f() { mut v := Vec::<String>::new(); v }\n",
                        });
  check_corpus("broken", {
                             "",
                             "fn",
                             "fn f(",
                             "fn f() {",
                             "}",
                             ")",
                             "(",
                             "((((((",
                             "}}}}",
                             "\"\"",
                             "'\"\"",
                             "@",
                             "fn f() { x := }",
                             "match {",
                             "struct {",
                             "impl {",
                             "if {",
                             "else {",
                             "fn f() { a := 1 } trailing garbage @@ $$",
                             "fn f() { /* unterminated\n",
                             "fn f() { // no newline at end",
                             "\x00\x01\x02",
                             "fn f() { ret }",
                             "fn f() { 1 + 2 * 3 - 4 }",
                             "a b c d",
                             ",,,,",
                             ";;;;",
                             "....",
                             "<<<<",
                             ">>>>",
                         });
  check_corpus("nesting", {
                              "fn f() { (((((((((1))))))))) }\n",
                              "fn f() { [[[[[[[[1]]]]]]]] }\n",
                              "fn f() { if a { if b { if c { g() } } } }\n",
                          });
}

TEST_CASE("A statement an unterminated comment follows keeps its layout") {
  // The comment the source never closed is a token the lexer reports,
  // so the newline in front of it still terminates the statement: the
  // expression's line reads the same on the pass over its own output.
  // The stray scalar and the reserved hash ride along because the
  // smallest reproducer carried them.
  const std::string source = std::string("+#\xC2\x83vv;/*#");
  FormatConfig narrow;
  narrow.line_length = 24;
  narrow.indent_width = 1;
  CHECK(idempotent(source, default_format_config()));
  CHECK(idempotent(source, narrow));
}

TEST_CASE("A hungry scalar that swallowed a tab keeps the line count") {
  // The error scalar sits next to a tab; the span the layout sees is
  // the scalar's width, and the pass over the layout reads the same
  // span the pass over the source did.
  const std::string source = std::string(
      "\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD"
      "\xEF\xBF\xBD"
      "\xEF\xBF\xBDRRR\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD\t\n"
      "\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF"
      "\xBD");
  FormatConfig narrow;
  narrow.line_length = 24;
  narrow.indent_width = 1;
  CHECK(idempotent(source, default_format_config()));
  CHECK(idempotent(source, narrow));
}

TEST_CASE("A gap a dropped semicolon leaves does not break the line") {
  // An error that eats the separator after it takes the chunk boundary
  // with it, so the pass over the layout reads one chunk where the
  // source had two, and the pinned gap between the error and the code
  // carries newlines into the middle of a flow. A group measured across
  // those newlines broke where the source's own pass fit; the measure
  // stops at the break, and the line the source fit stays put.
  const std::string source = std::string("\x00'\n;0&1+\n\n");
  FormatConfig narrow;
  narrow.line_length = 24;
  narrow.indent_width = 1;
  CHECK(idempotent(source, default_format_config()));
  CHECK(idempotent(source, narrow));
}

TEST_CASE("A literal the source never closed keeps its statement's semi") {
  // The newline after an unterminated literal terminates the statement
  // the literal sits in, so the insertion writes the semi the spelled
  // one wrote: the pass over the layout reads two chunks where the
  // source had two, and the line the source fit stays on one line.
  // Without it the layout's second pass read one chunk, the pinned gap
  // carried the blank line into the flow as hardlines, and the group
  // broke into an indented layout the first pass never wrote.
  const std::string source = std::string("=-=='#\n;\357\277\275");
  const std::string formatted = once(source);
  CHECK(formatted == std::string("= -= ='#\n\n\357\277\275\n"));
  FormatConfig narrow;
  narrow.line_length = 24;
  narrow.indent_width = 1;
  CHECK(idempotent(source, default_format_config()));
  CHECK(idempotent(source, narrow));
  CHECK(idempotent(formatted, default_format_config()));
}

TEST_CASE("Code an error precedes across a newline keeps its indent") {
  // The error's span eats the layout's break and indent, so the
  // semicolon the next pass inserts there is not the one this pass saw,
  // and a chunk boundary that rode on it would move with it: the code
  // after the error starts a chunk of its own, and the braces an
  // unclosed delimiter left open hold their line wherever the pass
  // started from.
  const std::string source = std::string(
      "{{"
      "\xC2\x8AZZ\xC2\x8B\n\n\n\n\n\n\n\n\x1a\x00\x00\x00\x00\x00\x00\x00\n\n\n"
      "\n{{");
  FormatConfig narrow;
  narrow.line_length = 24;
  narrow.indent_width = 1;
  CHECK(idempotent(source, default_format_config()));
  CHECK(idempotent(source, narrow));
}

TEST_CASE("A carriage return an error span ends in does not survive") {
  // A run of stray scalars sits against carriage returns and newlines
  // the lexer reads as trivia: the layout writes its own breaks there,
  // and the pass over them reads the same runs the pass over the
  // source did.
  const std::string source = std::string(
      "{sp\xC2\x83\xC2\x83\xC2\x83\xC2\x83\xC2\x83\xC2\x83\xC2\x83\xC2\x83\xC2"
      "\x83\r\n\n\n\n\n\n\n"
      "\xC2\x83\xC2\x83\xC2\x83\xC2\x83\xC2\x83\xC2\x83\xC2\x83?"
      "\xC2\x83\xC2\x83\xC2\x83\xC2\x83\xC2\x83\xC2\x83\xC2\x83\xC2\x83\xC2\x83"
      "\xC2\x83"
      "\xC2\x83\xC2\x83\xC2\x83\xC2\x83\xC2\x83\xC2\x83");
  FormatConfig narrow;
  narrow.line_length = 24;
  narrow.indent_width = 1;
  CHECK(idempotent(source, default_format_config()));
  CHECK(idempotent(source, narrow));
}

TEST_CASE("A bracket a line comment hides does not swallow the code") {
  // The comment rides the line it sits on, the semicolon the lexer
  // inserted at the newline stands for the break the comment's own
  // already wrote, and the bytes past it are the next line's indent --
  // the layout writes that indent once, and the error's span reads the
  // same wherever the pass started from.
  const std::string source = std::string("+{*[w//[\n\xEF\xBF\xBD");
  FormatConfig narrow;
  narrow.line_length = 24;
  narrow.indent_width = 1;
  CHECK(idempotent(source, default_format_config()));
  CHECK(idempotent(source, narrow));
}

TEST_CASE("A reference to a dereference keeps the dereference tight") {
  // A prefix operator touches its operand, and the mutability in front
  // of it is what lets the star read as one rather than as a product.
  CHECK(once("fn f() { g(&mut *p) }") == "fn f() {\n  g(&mut *p)\n}\n");
  CHECK(once("fn f() { ret take(&mut *(self as *mut S).y) }") ==
        "fn f() {\n  ret take(&mut *(self as *mut S).y)\n}\n");
  CHECK(idempotent_default("fn f() { g(&mut *p) }"));
}

TEST_CASE("A spelled semicolon ends the chunk the break before it ended") {
  // The lexer ends the statement at the line break and writes the
  // semicolon itself, so the one the source spelled on the next line
  // stands alone. A closer on the line after it suppresses the breaks the
  // layout writes between chunks, so the chunk the pair ends has to carry
  // the spelled flag: the layout then writes the semicolon, and the gap
  // the source left stays a gap the pass over the layout finds again.
  const std::string source = "a\n;)b";
  CHECK(once(source) == "a;\n\n) b\n");
  FormatConfig narrow;
  narrow.line_length = 24;
  narrow.indent_width = 1;
  CHECK(idempotent_default(source));
  CHECK(idempotent(source, narrow));
}

TEST_CASE("A break in a pinned gap lays the flow out broken") {
  // The gap around an error token is pinned so a second pass re-lexes the
  // same stream; a break in it is a break in the layout too. Left as
  // bytes inside one text, a group reads the stop as its own line ending
  // and keeps the rest of the flow flat, which the next pass, reading
  // real breaks, does not write back.
  const std::string source = "'\n;>{{\xC2\xBB>";
  CHECK(idempotent_default(source));
  FormatConfig narrow;
  narrow.line_length = 24;
  narrow.indent_width = 1;
  CHECK(idempotent(source, narrow));
}

TEST_CASE("A line comment's own break is not pinned again before a closer") {
  // The flow writes the break that ends a line comment itself. The
  // source's first newline after the comment is that same break, so
  // pinning it into the group's trailing gap writes two; every pass
  // then turns the layout's break into another pinned one.
  std::string source = "=2######(\x00\x00";
  source.append(24, static_cast<char>(0xd0));
  source += "+///";
  source.append(4, static_cast<char>(0xd0));
  source += "\x00\n)EP";
  CHECK(idempotent_default(source));
  FormatConfig narrow;
  narrow.line_length = 24;
  narrow.indent_width = 1;
  CHECK(idempotent(source, narrow));
}

TEST_CASE("Deeply nested input does not exhaust the stack") {
  std::string source;
  for (usize i = 0; i < 600; ++i) {
    source += "fn f() { ret ((((";
  }
  source += '1';
  for (usize i = 0; i < 600; ++i) {
    source += ")))) }";
  }
  const std::string out = once(source);
  CHECK(!out.empty());
  CHECK(idempotent_default(source));
}

TEST_CASE("Every configuration in a range keeps the output idempotent") {
  const std::string source =
      "struct Point { x: i32, y: i32 }\n"
      "fn f() { ret Point { x: 100000000000, y: -200000000000 } }\n";
  for (usize width = 8; width <= 120; width += 8) {
    FormatConfig config;
    config.line_length = width;
    INFO("width: ", width);
    CHECK(idempotent(source, config));
  }
}

TEST_CASE("Asm operand heads keep their registers tight") {
  // `in` is the loop keyword reused as an asm operand head, beside the
  // identifier heads `out` and `inout`; the keyword alone used to take
  // a space before its register. A for-loop's `in` is not an operand
  // head, and a parenthesized iterable keeps its space. `asm` itself
  // reads as an identifier before its `(`, so it prints tight the way
  // a call does.
  CHECK(once("fn f(a: i64) -> i64 { ret unsafe { asm (\"syscall\", in "
             "(\"rdi\") a) } }") ==
        "fn f(a: i64) -> i64 {\n"
        "  ret unsafe { asm(\"syscall\", in(\"rdi\") a) }\n"
        "}\n");
  CHECK(once("fn f(a: i64) -> i64 { ret unsafe { asm (\"syscall\" in (\"rdi\") "
             "a) } }") ==
        "fn f(a: i64) -> i64 {\n"
        "  ret unsafe { asm(\"syscall\" in(\"rdi\") a) }\n"
        "}\n");
  CHECK(once("fn f() -> i32 { s := 0\nfor i in (0..10) { s += i }\nret s }") ==
        "fn f() -> i32 {\n"
        "  s := 0\n"
        "  for i in (0..10) {\n"
        "    s += i\n"
        "  }\n"
        "  ret s\n"
        "}\n");
  CHECK(
      idempotent_default("fn f(a: i64) -> i64 { ret unsafe { asm (\"syscall\", "
                         "in (\"rdi\") a) } }"));
}

TEST_CASE("Consecutive module-level constants group like imports") {
  const std::string source =
      "const A: usize := 1\n"
      "pub const B: usize := 2\n"
      "static C: usize := 3\n"
      "fn f() -> usize { ret A }\n";
  const std::string expected =
      "const A: usize := 1\n"
      "pub const B: usize := 2\n"
      "static C: usize := 3\n"
      "\n"
      "fn f() -> usize {\n"
      "  ret A\n"
      "}\n";
  CHECK(once(source) == expected);
  CHECK(idempotent_default(source));
}

}  // namespace alcy_fmt
