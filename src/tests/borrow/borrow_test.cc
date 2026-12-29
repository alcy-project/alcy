// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "borrow/borrow.h"

#include <deque>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "analyzer/resolve.h"
#include "analyzer/types.h"
#include "ast/ast.h"
#include "diag/bag.h"
#include "diag/diagnostic.h"
#include "diag/origin.h"
#include "diag/span.h"
#include "doctest/doctest.h"
#include "fpag/base/result.h"
#include "i18n/language.h"
#include "ir/symbol_table.h"
#include "ir/type.h"
#include "lowering/lowering.h"
#include "pipeline/parse.h"
#include "pipeline/pipeline_context.h"
#include "source/source.h"
#include "tests/util/test_util.h"
#include "tests/util/virtual_source.h"

namespace borrow {

namespace {

struct Fixture {
  // Resolution runs through the pipeline's parse, which is where the
  // items come from, so the context owns the arena, the bag, and the
  // interner the cases inspect.
  pipeline::PipelineContext ctx{i18n::Language::EnUs};
  ast::AstArena& ast = ctx.ast;
  diag::DiagBag& bag = ctx.bag;
  source::SourceManager& sources = ctx.sources;
  ir::SymbolTable& strings = ctx.strings;
};

// The sources one case declared, held in memory. It stands in for a
// scratch directory and keeps the `dir` name so the cases below read the
// way they were written.
using VirtualDir = tests::DeclaredSources;

bool check_case(
    VirtualDir& dir,
    std::string_view root_rel,
    std::initializer_list<std::string_view> rels,
    Fixture& f,
    std::initializer_list<std::pair<std::string_view, std::string_view>>
        prelude = {}) {
  std::vector<analyzer::ModuleInput> inputs;
  source::FileId root = source::UNKNOWN_FILE;
  std::deque<std::string> name_storage;
  for (std::string_view rel : rels) {
    std::optional<analyzer::ModuleInput> input = tests::register_source(
        f.sources, dir, rel, rel == root_rel, name_storage);
    if (!input.has_value()) {
      continue;
    }
    if (rel == root_rel) {
      root = input->id;
    }
    inputs.push_back(*input);
  }
  std::deque<std::string> prelude_storage;
  std::vector<analyzer::ModuleInput> prelude_inputs;
  for (const auto& [name, rel] : prelude) {
    const tests::VirtualSource* const file = dir.find(rel);
    if (file == nullptr) {
      continue;
    }
    prelude_storage.emplace_back(name);
    // A staged prelude source is a package facade, so its public
    // surface is in scope without a `use`.
    prelude_inputs.push_back({prelude_storage.back(),
                              f.sources.add_virtual(file->name, file->bytes),
                              true});
  }
  base::Result<analyzer::ModuleTree, diag::Reported> tree_result =
      pipeline::resolve_inputs(f.ctx, root, inputs, "testpkg", prelude_inputs);
  if (tree_result.is_err() || f.bag.has_errors()) {
    return false;
  }
  analyzer::ModuleTree tree = std::move(tree_result).unwrap();
  base::Result<analyzer::CheckedPackage, diag::Reported> checked_result =
      analyzer::check_package(tree, ir::PointerWidth::W64, f.ast, f.bag,
                              f.strings);
  if (checked_result.is_err() || f.bag.has_errors()) {
    return false;
  }
  base::Result<lowering::LoweredPackage, diag::Reported> lowered_result =
      lowering::lower_package(std::move(checked_result).unwrap(),
                              ir::PointerWidth::W64, "x86_64", f.ast, f.strings,
                              f.bag);
  if (lowered_result.is_err() || f.bag.has_errors()) {
    return false;
  }
  if (check_borrows(std::move(lowered_result).unwrap(), f.bag, f.strings)
          .is_err()) {
    return false;
  }
  return !f.bag.has_errors();
}

// Whether some diagnostic carries this label naming a span other
// than its primary span.
bool has_origin_label(const diag::DiagBag& bag, std::string_view message) {
  for (u32 i = 0; i < bag.size(); ++i) {
    const diag::Diagnostic* diag = bag.at(i);
    if (diag == nullptr) {
      continue;
    }
    const std::optional<diag::Span> primary = diag->primary_text_span();
    for (u32 j = 0; j < diag->related_count; ++j) {
      const diag::Annotation& label = diag->related[j];
      if (label.origin.kind != diag::OriginKind::Text ||
          !label.origin.storage.text.has_range) {
        continue;
      }
      const diag::TextOrigin& text = label.origin.storage.text;
      const diag::Span span{text.file, text.offset, text.length};
      if (label.message == message &&
          (!primary.has_value() || !(span == *primary))) {
        return true;
      }
    }
  }
  return false;
}

}  // namespace

TEST_CASE("Borrow accepts shared borrows") {
  VirtualDir dir;
  const bool setup = tests::write_all(dir, {{"main.al",
                                             "struct Point { x: i32 }\n"
                                             "fn get(p: &Point) -> i32 {\n"
                                             "  ret p.x\n"
                                             "}\n"
                                             "fn main() {\n"
                                             "  pt := Point { x: 1 }\n"
                                             "  a := &pt\n"
                                             "  b := &pt\n"
                                             "  _ := get(a) + get(b)\n"
                                             "}\n"}});
  CHECK(setup);
  if (!setup) {
    return;
  }

  Fixture f;
  CHECK(check_case(dir, "main.al", {"main.al"}, f));
}

TEST_CASE("Borrow rejects exclusive conflicts") {
  VirtualDir dir;
  const bool setup = tests::write_all(dir, {{"main.al",
                                             "fn main() {\n"
                                             "  x := 1\n"
                                             "  m := &mut x\n"
                                             "  n := &mut x\n"
                                             "  _ := m\n"
                                             "  _ := n\n"
                                             "}\n"}});
  CHECK(setup);
  if (!setup) {
    return;
  }

  Fixture f;
  CHECK(!check_case(dir, "main.al", {"main.al"}, f));
  CHECK(f.bag.has_errors());
}

TEST_CASE("Borrow conflict carries borrow label") {
  VirtualDir dir;
  const bool setup = tests::write_all(dir, {{"main.al",
                                             "fn main() {\n"
                                             "  x := 1\n"
                                             "  m := &mut x\n"
                                             "  n := &mut x\n"
                                             "  _ := m\n"
                                             "  _ := n\n"
                                             "}\n"}});
  CHECK(setup);
  if (!setup) {
    return;
  }

  Fixture f;
  CHECK(!check_case(dir, "main.al", {"main.al"}, f));
  CHECK(f.bag.has_errors());
  CHECK(has_origin_label(f.bag, "borrowed here"));
}

TEST_CASE("Borrow rejects mixed conflicts") {
  VirtualDir dir;
  const bool setup = tests::write_all(dir, {{"main.al",
                                             "fn main() {\n"
                                             "  x := 1\n"
                                             "  r := &x\n"
                                             "  m := &mut x\n"
                                             "  _ := r\n"
                                             "  _ := m\n"
                                             "}\n"}});
  CHECK(setup);
  if (!setup) {
    return;
  }

  Fixture f;
  CHECK(!check_case(dir, "main.al", {"main.al"}, f));
  CHECK(f.bag.has_errors());
}

TEST_CASE("Borrow expires at last use") {
  VirtualDir dir;
  const bool setup = tests::write_all(dir, {{"main.al",
                                             "fn main() {\n"
                                             "  x := 1\n"
                                             "  m := &mut x\n"
                                             "  _ := m\n"
                                             "  n := &mut x\n"
                                             "  _ := n\n"
                                             "}\n"}});
  CHECK(setup);
  if (!setup) {
    return;
  }

  Fixture f;
  CHECK(check_case(dir, "main.al", {"main.al"}, f));
}

TEST_CASE("Borrow rejects use after move") {
  VirtualDir dir;
  const bool setup = tests::write_all(dir, {{"main.al",
                                             "struct H { r: &mut i32 }\n"
                                             "fn main() {\n"
                                             "  x := 1\n"
                                             "  h := H { r: &mut x }\n"
                                             "  y := h\n"
                                             "  _ := y\n"
                                             "  _ := h\n"
                                             "}\n"}});
  CHECK(setup);
  if (!setup) {
    return;
  }

  Fixture f;
  CHECK(!check_case(dir, "main.al", {"main.al"}, f));
  CHECK(f.bag.has_errors());
  CHECK(has_origin_label(f.bag, "moved here"));
}

TEST_CASE("Borrow reads a reference a cast borrows") {
  VirtualDir dir;
  const bool setup =
      tests::write_all(dir, {{"main.al",
                              "fn read_twice(r: &mut u8) -> u8 {\n"
                              "  p := r as *u8\n"
                              "  address := r as usize\n"
                              "  if address == 0usize {\n"
                              "    ret 0u8\n"
                              "  }\n"
                              "  _ := p\n"
                              "  ret *r\n"
                              "}\n"
                              "fn main() {\n"
                              "  x := 7u8\n"
                              "  _ := read_twice(&mut x)\n"
                              "}\n"}});
  CHECK(setup);
  if (!setup) {
    return;
  }

  Fixture f;
  CHECK(check_case(dir, "main.al", {"main.al"}, f));
}

TEST_CASE("Borrow keeps a method's self after the self cast") {
  VirtualDir dir;
  const bool setup =
      tests::write_all(dir, {{"main.al",
                              "struct H { len: usize, first: u8 }\n"
                              "impl H {\n"
                              "  fn peek(self: &mut Self) -> *u8 {\n"
                              "    ret self as *Self as *u8\n"
                              "  }\n"
                              "  fn read_after(self: &mut Self) -> usize {\n"
                              "    p := self as *Self as *u8\n"
                              "    n := self.len\n"
                              "    _ := p\n"
                              "    ret n\n"
                              "  }\n"
                              "}\n"
                              "fn main() {\n"
                              "  mut h := H { len: 2usize, first: 5u8 }\n"
                              "  _ := h.peek()\n"
                              "  _ := h.read_after()\n"
                              "}\n"}});
  CHECK(setup);
  if (!setup) {
    return;
  }

  Fixture f;
  CHECK(check_case(dir, "main.al", {"main.al"}, f));
}

TEST_CASE("Borrow move origin stays at the first move") {
  VirtualDir dir;
  const bool setup = tests::write_all(dir, {{"main.al",
                                             "struct H { r: &mut i32 }\n"
                                             "fn main() {\n"
                                             "  x := 1\n"
                                             "  h := H { r: &mut x }\n"
                                             "  a := h\n"
                                             "  b := h\n"
                                             "  c := h\n"
                                             "  _ := a\n"
                                             "  _ := b\n"
                                             "  _ := c\n"
                                             "}\n"}});
  CHECK(setup);
  if (!setup) {
    return;
  }

  Fixture f;
  CHECK(!check_case(dir, "main.al", {"main.al"}, f));
  CHECK(f.bag.has_errors());
  // Two reads of the one moved value join the one finding: the header
  // names the value, every use span carries its action as a label, and
  // the single "moved here" label names the first move - the later
  // `b := h` read a moved value and never moved anything, so it does
  // not take over the provenance.
  std::vector<diag::Span> origins;
  u32 findings = 0;
  for (u32 i = 0; i < f.bag.size(); ++i) {
    const diag::Diagnostic* diag = f.bag.at(i);
    if (diag == nullptr ||
        diag->message.find("Use of moved") == std::string_view::npos) {
      continue;
    }
    ++findings;
    CHECK(diag->message == "Use of moved `h`");
    CHECK(diag->primary.message == "read");
    CHECK(diag->related_count == 2);
    CHECK(diag->related[0].message == "moved here");
    CHECK(diag->related[1].message == "read");
    const diag::TextOrigin& text = diag->related[0].origin.storage.text;
    origins.push_back(diag::Span{text.file, text.offset, text.length});
  }
  CHECK(findings == 1);
  if (origins.size() == 1) {
    const std::optional<std::string_view> bytes =
        f.sources.bytes(origins[0].file);
    CHECK(bytes.has_value());
    if (bytes.has_value()) {
      // The origin is the span of the first move's statement, `a := h`,
      // which is what a move label names.
      const usize name = bytes->find("a := h");
      CHECK(name != std::string_view::npos);
      if (name != std::string_view::npos) {
        CHECK(origins[0].offset == name);
        CHECK(origins[0].length == 6);
      }
    }
  }
}

TEST_CASE("Borrow move label survives branch joins") {
  VirtualDir dir;
  const bool setup = tests::write_all(dir, {{"main.al",
                                             "struct H { r: &mut i32 }\n"
                                             "fn choose(b: bool) {\n"
                                             "  x := 1\n"
                                             "  h := H { r: &mut x }\n"
                                             "  if b {\n"
                                             "    y := h\n"
                                             "    _ := y\n"
                                             "  } else {\n"
                                             "    z := h\n"
                                             "    _ := z\n"
                                             "  }\n"
                                             "  _ := h\n"
                                             "}\n"}});
  CHECK(setup);
  if (!setup) {
    return;
  }

  Fixture f;
  CHECK(!check_case(dir, "main.al", {"main.al"}, f));
  CHECK(f.bag.has_errors());
  CHECK(has_origin_label(f.bag, "moved here"));
}

TEST_CASE("Borrow rejects a read after a by-value call move") {
  VirtualDir dir;
  const bool setup = tests::write_all(dir, {{"main.al",
                                             "struct H { r: &mut i32 }\n"
                                             "fn consume(h: H) -> i32 {\n"
                                             "  ret *h.r\n"
                                             "}\n"
                                             "fn main() {\n"
                                             "  x := 1\n"
                                             "  h := H { r: &mut x }\n"
                                             "  n := consume(h)\n"
                                             "  _ := n\n"
                                             "  _ := h.r\n"
                                             "}\n"}});
  CHECK(setup);
  if (!setup) {
    return;
  }

  Fixture f;
  CHECK(!check_case(dir, "main.al", {"main.al"}, f));
  CHECK(f.bag.has_errors());
}

TEST_CASE("Borrow reads a moved value into the call that moved it") {
  VirtualDir dir;
  const bool setup = tests::write_all(
      dir, {{"main.al",
             "struct H { n: i32 }\n"
             "fn consume(h: H) -> i32 {\n"
             "  ret h.n\n"
             "}\n"
             "fn main() {\n"
             "  h := H { n: 1 }\n"
             "  if consume(h) != 1 {\n"
             "    panic(\"bad\")\n"
             "  }\n"
             "}\n"},
            {"core.al", "pub intrinsic fn panic(msg: str) -> !;\n"}});
  CHECK(setup);
  if (!setup) {
    return;
  }

  Fixture f;
  CHECK(check_case(dir, "main.al", {"main.al"}, f, {{"core", "core.al"}}));
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Borrow checks the staged member a run builds") {
  VirtualDir dir;
  const bool setup =
      tests::write_all(dir, {{"main.al",
                              "fn main() {\n"
                              "  h := H::make()\n"
                              "  _ := h.len\n"
                              "}\n"},
                             {"member.al",
                              "pub struct Own { r: &mut i32, pub len: usize }\n"
                              "pub struct H { pub len: usize }\n"
                              "impl H {\n"
                              "  pub fn make() -> H {\n"
                              "    ret H { len: 1usize }\n"
                              "  }\n"
                              "  pub fn broken(self: &mut Self) -> usize {\n"
                              "    mut slot := 0i32\n"
                              "    o := Own { r: &mut slot, len: 3usize }\n"
                              "    w := o\n"
                              "    _ := w\n"
                              "    ret self.len + o.len\n"
                              "  }\n"
                              "}\n"}});
  CHECK(setup);
  if (!setup) {
    return;
  }

  Fixture f;
  // The staged member spells the run's own package: its bodies are the
  // ones this run answers for, called or not, so the move the method
  // holds is this run's to report.
  CHECK(
      !check_case(dir, "main.al", {"main.al"}, f, {{"testpkg", "member.al"}}));
  CHECK(f.bag.has_errors());
}

TEST_CASE("Borrow leaves a read package's bodies to the caller's run") {
  VirtualDir dir;
  const bool setup =
      tests::write_all(dir, {{"main.al",
                              "fn main() {\n"
                              "  h := H::make()\n"
                              "  _ := h.len\n"
                              "}\n"},
                             {"member.al",
                              "pub struct Own { r: &mut i32, pub len: usize }\n"
                              "pub struct H { pub len: usize }\n"
                              "impl H {\n"
                              "  pub fn make() -> H {\n"
                              "    ret H { len: 1usize }\n"
                              "  }\n"
                              "  pub fn broken(self: &mut Self) -> usize {\n"
                              "    mut slot := 0i32\n"
                              "    o := Own { r: &mut slot, len: 3usize }\n"
                              "    w := o\n"
                              "    _ := w\n"
                              "    ret self.len + o.len\n"
                              "  }\n"
                              "}\n"}});
  CHECK(setup);
  if (!setup) {
    return;
  }

  Fixture f;
  // The staged member is one the run only reads: its bodies lower when
  // a caller's call graph names them, so the uncalled method waits for
  // the run that owns the member.
  CHECK(check_case(dir, "main.al", {"main.al"}, f, {{"other", "member.al"}}));
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Borrow rejects a write through a reborrow") {
  VirtualDir dir;
  const bool setup = tests::write_all(dir, {{"main.al",
                                             "fn g(mut b: &mut i32) -> i32 {\n"
                                             "  x := &*b\n"
                                             "  *b = 1\n"
                                             "  ret *x\n"
                                             "}\n"
                                             "fn main() {\n"
                                             "  mut n := 0\n"
                                             "  _ := g(&mut n)\n"
                                             "}\n"}});
  CHECK(setup);
  if (!setup) {
    return;
  }

  Fixture f;
  CHECK(!check_case(dir, "main.al", {"main.al"}, f));
  CHECK(f.bag.has_errors());
}

TEST_CASE("Borrow accepts a read through a shared receiver") {
  VirtualDir dir;
  const bool setup =
      tests::write_all(dir, {{"main.al",
                              "struct S { n: i32 }\n"
                              "impl S {\n"
                              "  fn get(self: &Self) -> &i32 {\n"
                              "    ret &self.n\n"
                              "  }\n"
                              "  fn bump(mut self: &mut Self) {\n"
                              "    self.n = self.n + 1\n"
                              "  }\n"
                              "}\n"
                              "fn read_only(s: &S) -> i32 {\n"
                              "  r := s.get()\n"
                              "  ret *r\n"
                              "}\n"
                              "fn main() {\n"
                              "  x := S { n: 1 }\n"
                              "  mut y := S { n: 1 }\n"
                              "  _ := x.get()\n"
                              "  _ := read_only(&x)\n"
                              "  y.bump()\n"
                              "  r := y.get()\n"
                              "  _ := *r\n"
                              "}\n"}});
  CHECK(setup);
  if (!setup) {
    return;
  }

  Fixture f;
  CHECK(check_case(dir, "main.al", {"main.al"}, f));
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Borrow joins maybe-moves across branches") {
  VirtualDir dir;
  const bool setup = tests::write_all(dir, {{"main.al",
                                             "struct H { r: &mut i32 }\n"
                                             "fn main() {\n"
                                             "  mut x := 0\n"
                                             "  h := H { r: &mut x }\n"
                                             "  mut c := true\n"
                                             "  if c {\n"
                                             "    g := h\n"
                                             "    c = false\n"
                                             "    _ := g\n"
                                             "  }\n"
                                             "  _ := h\n"
                                             "}\n"}});
  CHECK(setup);
  if (!setup) {
    return;
  }

  Fixture f;
  CHECK(!check_case(dir, "main.al", {"main.al"}, f));
  CHECK(f.bag.has_errors());
}

TEST_CASE("Borrow keeps sibling branches independent") {
  VirtualDir dir;
  const bool setup = tests::write_all(dir, {{"main.al",
                                             "struct H { r: &mut i32 }\n"
                                             "fn main() {\n"
                                             "  mut x := 0\n"
                                             "  h := H { r: &mut x }\n"
                                             "  mut c := true\n"
                                             "  if c {\n"
                                             "    g := h\n"
                                             "    _ := g\n"
                                             "  } else {\n"
                                             "    _ := h\n"
                                             "  }\n"
                                             "}\n"}});
  CHECK(setup);
  if (!setup) {
    return;
  }

  Fixture f;
  CHECK(check_case(dir, "main.al", {"main.al"}, f));
}

TEST_CASE("Borrow catches loop-carried moves") {
  VirtualDir dir;
  const bool setup = tests::write_all(dir, {{"main.al",
                                             "struct H { r: &mut i32 }\n"
                                             "fn main() {\n"
                                             "  mut x := 0\n"
                                             "  h := H { r: &mut x }\n"
                                             "  mut i := 0\n"
                                             "  while i < 3 {\n"
                                             "    g := h\n"
                                             "    _ := g\n"
                                             "    i = i + 1\n"
                                             "  }\n"
                                             "}\n"}});
  CHECK(setup);
  if (!setup) {
    return;
  }

  Fixture f;
  CHECK(!check_case(dir, "main.al", {"main.al"}, f));
  CHECK(f.bag.has_errors());
}

TEST_CASE("Borrow expires loans across loop iterations") {
  VirtualDir dir;
  const bool setup = tests::write_all(dir, {{"main.al",
                                             "fn main() {\n"
                                             "  mut x := 1\n"
                                             "  while x < 10 {\n"
                                             "    r := &mut x\n"
                                             "    _ := r\n"
                                             "    x = x + 1\n"
                                             "  }\n"
                                             "}\n"}});
  CHECK(setup);
  if (!setup) {
    return;
  }

  Fixture f;
  CHECK(check_case(dir, "main.al", {"main.al"}, f));
}

TEST_CASE("Borrow rejects conflicting loop borrows") {
  VirtualDir dir;
  const bool setup = tests::write_all(dir, {{"main.al",
                                             "fn main() {\n"
                                             "  mut x := 1\n"
                                             "  m := &mut x\n"
                                             "  mut i := 0\n"
                                             "  while i < 3 {\n"
                                             "    i = i + 1\n"
                                             "    if i == 2 {\n"
                                             "      n := &mut x\n"
                                             "      _ := n\n"
                                             "    }\n"
                                             "  }\n"
                                             "  _ := m\n"
                                             "}\n"}});
  CHECK(setup);
  if (!setup) {
    return;
  }

  Fixture f;
  CHECK(!check_case(dir, "main.al", {"main.al"}, f));
  CHECK(f.bag.has_errors());
}

TEST_CASE("Borrow rejects use after by-value match") {
  VirtualDir dir;
  const bool setup = tests::write_all(dir, {{"main.al",
                                             "enum E { A(&mut i32), B }\n"
                                             "fn main() {\n"
                                             "  mut x := 1\n"
                                             "  v := E::A(&mut x)\n"
                                             "  r := match v {\n"
                                             "    E::A(y) => 1,\n"
                                             "    E::B => 0,\n"
                                             "  }\n"
                                             "  _ := v\n"
                                             "  _ := r\n"
                                             "}\n"}});
  CHECK(setup);
  if (!setup) {
    return;
  }

  Fixture f;
  CHECK(!check_case(dir, "main.al", {"main.al"}, f));
  CHECK(f.bag.has_errors());
}

TEST_CASE("Borrow tracks loans spilled into aggregates") {
  VirtualDir dir;
  const bool setup = tests::write_all(dir, {{"main.al",
                                             "struct H { r: &mut i32 }\n"
                                             "fn main() {\n"
                                             "  mut x := 1\n"
                                             "  r := &mut x\n"
                                             "  h := H { r: r }\n"
                                             "  m := &mut x\n"
                                             "  _ := m\n"
                                             "  _ := h\n"
                                             "}\n"}});
  CHECK(setup);
  if (!setup) {
    return;
  }

  Fixture f;
  CHECK(!check_case(dir, "main.al", {"main.al"}, f));
  CHECK(f.bag.has_errors());
}

TEST_CASE("Borrow reifies only returned parameters") {
  VirtualDir dir;
  const bool setup =
      tests::write_all(dir, {{"main.al",
                              "fn fst(a: &i32, b: &i32) -> &i32 {\n"
                              "  ret a\n"
                              "}\n"
                              "fn main() {\n"
                              "  p := 1\n"
                              "  q := 2\n"
                              "  x := fst(&p, &q)\n"
                              "  m := &mut q\n"
                              "  _ := x\n"
                              "  _ := m\n"
                              "}\n"}});
  CHECK(setup);
  if (!setup) {
    return;
  }

  Fixture f;
  CHECK(check_case(dir, "main.al", {"main.al"}, f));
}

TEST_CASE("Borrow summarizes struct returns") {
  VirtualDir dir;
  const bool setup =
      tests::write_all(dir, {{"main.al",
                              "struct H { r: &mut i32 }\n"
                              "fn wrap(r: &mut i32, s: &i32) -> H {\n"
                              "  ret H { r: r }\n"
                              "}\n"
                              "fn main() {\n"
                              "  mut x := 1\n"
                              "  y := 2\n"
                              "  h := wrap(&mut x, &y)\n"
                              "  m := &mut y\n"
                              "  _ := h\n"
                              "  _ := m\n"
                              "}\n"}});
  CHECK(setup);
  if (!setup) {
    return;
  }

  Fixture f;
  CHECK(check_case(dir, "main.al", {"main.al"}, f));
}

TEST_CASE("Borrow rejects conflicts through summaries") {
  VirtualDir dir;
  const bool setup = tests::write_all(dir, {{"main.al",
                                             "struct H { r: &mut i32 }\n"
                                             "fn proj(h: H) -> &mut i32 {\n"
                                             "  ret h.r\n"
                                             "}\n"
                                             "fn main() {\n"
                                             "  mut x := 1\n"
                                             "  h := H { r: &mut x }\n"
                                             "  r := proj(h)\n"
                                             "  n := &mut x\n"
                                             "  _ := n\n"
                                             "  _ := r\n"
                                             "}\n"}});
  CHECK(setup);
  if (!setup) {
    return;
  }

  Fixture f;
  CHECK(!check_case(dir, "main.al", {"main.al"}, f));
  CHECK(f.bag.has_errors());
}

TEST_CASE("Borrow summarizes recursive functions") {
  VirtualDir dir;
  const bool setup = tests::write_all(dir, {{"main.al",
                                             "fn f(n: i32, x: &i32) -> &i32 {\n"
                                             "  if n <= 0 {\n"
                                             "    ret x\n"
                                             "  }\n"
                                             "  ret f(n - 1, x)\n"
                                             "}\n"
                                             "fn main() {\n"
                                             "  a := 1\n"
                                             "  r := f(3, &a)\n"
                                             "  _ := r\n"
                                             "}\n"}});
  CHECK(setup);
  if (!setup) {
    return;
  }

  Fixture f;
  CHECK(check_case(dir, "main.al", {"main.al"}, f));
}

TEST_CASE("Borrow iterates summaries to a fixed point") {
  VirtualDir dir;
  const bool setup = tests::write_all(dir, {{"main.al",
                                             "fn a(n: i32, x: &i32) -> &i32 {\n"
                                             "  ret b(n, x)\n"
                                             "}\n"
                                             "fn b(n: i32, x: &i32) -> &i32 {\n"
                                             "  if n <= 0 {\n"
                                             "    ret x\n"
                                             "  }\n"
                                             "  ret a(n - 1, x)\n"
                                             "}\n"
                                             "fn main() {\n"
                                             "  p := 1\n"
                                             "  r := a(2, &p)\n"
                                             "  m := &mut p\n"
                                             "  _ := r\n"
                                             "  _ := m\n"
                                             "}\n"}});
  CHECK(setup);
  if (!setup) {
    return;
  }

  Fixture f;
  CHECK(!check_case(dir, "main.al", {"main.al"}, f));
  CHECK(f.bag.has_errors());
}

TEST_CASE("Borrow rejects assignment while borrowed") {
  VirtualDir dir;
  const bool setup = tests::write_all(dir, {{"main.al",
                                             "fn main() {\n"
                                             "  mut a := 1\n"
                                             "  r := &mut a\n"
                                             "  a = 10\n"
                                             "  _ := r\n"
                                             "}\n"}});
  CHECK(setup);
  if (!setup) {
    return;
  }

  Fixture f;
  CHECK(!check_case(dir, "main.al", {"main.al"}, f));
  CHECK(f.bag.has_errors());
}

TEST_CASE("Borrow rejects moves under live loans") {
  VirtualDir dir;
  const bool setup = tests::write_all(dir, {{"main.al",
                                             "struct H { r: &mut i32 }\n"
                                             "fn main() {\n"
                                             "  x := 1\n"
                                             "  h := H { r: &mut x }\n"
                                             "  r := &h\n"
                                             "  y := h\n"
                                             "  _ := y\n"
                                             "  _ := r\n"
                                             "}\n"}});
  CHECK(setup);
  if (!setup) {
    return;
  }

  Fixture f;
  CHECK(!check_case(dir, "main.al", {"main.al"}, f));
  CHECK(f.bag.has_errors());
}

TEST_CASE("Borrow rejects escaping references") {
  VirtualDir dir;
  const bool setup = tests::write_all(dir, {{"main.al",
                                             "fn f() -> &i32 {\n"
                                             "  x := 1\n"
                                             "  ret &x\n"
                                             "}\n"}});
  CHECK(setup);
  if (!setup) {
    return;
  }

  Fixture f;
  CHECK(!check_case(dir, "main.al", {"main.al"}, f));
  CHECK(f.bag.has_errors());
}

TEST_CASE("Borrow escape carries borrow label") {
  VirtualDir dir;
  const bool setup = tests::write_all(dir, {{"main.al",
                                             "fn f() -> &i32 {\n"
                                             "  x := 1\n"
                                             "  ret &x\n"
                                             "}\n"}});
  CHECK(setup);
  if (!setup) {
    return;
  }

  Fixture f;
  CHECK(!check_case(dir, "main.al", {"main.al"}, f));
  CHECK(f.bag.has_errors());
  CHECK(has_origin_label(f.bag, "borrowed here"));
}

TEST_CASE("Borrow accepts a read through a borrowed capture") {
  VirtualDir dir;
  const bool setup = tests::write_all(dir, {{"main.al",
                                             "struct M { v: i32 }\n"
                                             "fn main() {\n"
                                             "  m := M { v: 1 }\n"
                                             "  g := [&m] (k: i32) -> m.v + k\n"
                                             "  _ := g(0)\n"
                                             "}\n"}});
  CHECK(setup);
  if (!setup) {
    return;
  }

  Fixture f;
  CHECK(check_case(dir, "main.al", {"main.al"}, f));
}

TEST_CASE("Borrow rejects a move through a borrowed capture") {
  VirtualDir dir;
  const bool setup =
      tests::write_all(dir, {{"main.al",
                              "struct M { s: &mut i32 }\n"
                              "fn take(x: M) -> i32 {\n"
                              "  ret 0\n"
                              "}\n"
                              "fn main() {\n"
                              "  x := 1\n"
                              "  m := M { s: &mut x }\n"
                              "  g := [&m] (k: i32) -> take(m) + k\n"
                              "  _ := g(0)\n"
                              "}\n"}});
  CHECK(setup);
  if (!setup) {
    return;
  }

  Fixture f;
  CHECK(!check_case(dir, "main.al", {"main.al"}, f));
  CHECK(f.bag.has_errors());
}

TEST_CASE("Borrow accepts parameter returns") {
  VirtualDir dir;
  const bool setup = tests::write_all(dir, {{"main.al",
                                             "fn id(p: &i32) -> &i32 {\n"
                                             "  ret p\n"
                                             "}\n"
                                             "fn main() {\n"
                                             "  x := 1\n"
                                             "  _ := id(&x)\n"
                                             "}\n"}});
  CHECK(setup);
  if (!setup) {
    return;
  }

  Fixture f;
  CHECK(check_case(dir, "main.al", {"main.al"}, f));
}

TEST_CASE("Borrow error in a clone carries its instantiation path") {
  // The use-after-move lives in a generic body; the specialization the
  // call produced clones it, and the diagnostic reported from the clone
  // walks the instantiation path as evaluation annotations, from the
  // call site out.
  constexpr std::string_view BYTES =
      "fn consume<T>(x: T) -> i32 {\n"
      "  y := x\n"
      "  _ := y\n"
      "  ret size_of::<T>()\n"
      "}\n"
      "fn main() -> i32 {\n"
      "  ret consume(1u8)\n"
      "}\n";
  VirtualDir dir;
  CHECK(tests::write_all(dir, {{"main.al", BYTES}}));

  Fixture f;
  std::vector<analyzer::ModuleInput> inputs;
  std::deque<std::string> name_storage;
  source::FileId root = source::UNKNOWN_FILE;
  const std::optional<analyzer::ModuleInput> input =
      tests::register_source(f.sources, dir, "main.al", true, name_storage);
  CHECK(input.has_value());
  if (!input.has_value()) {
    return;
  }
  root = input->id;
  inputs.push_back(*input);
  base::Result<analyzer::ModuleTree, diag::Reported> tree_result =
      pipeline::resolve_inputs(f.ctx, root, inputs, "testpkg", {});
  CHECK(tree_result.is_ok());
  if (tree_result.is_err() || f.bag.has_errors()) {
    return;
  }
  analyzer::ModuleTree tree = std::move(tree_result).unwrap();
  base::Result<analyzer::CheckedPackage, diag::Reported> checked_result =
      analyzer::check_package(tree, ir::PointerWidth::W64, f.ast, f.bag,
                              f.strings);
  CHECK(checked_result.is_ok());
  if (checked_result.is_err() || f.bag.has_errors()) {
    return;
  }
  base::Result<lowering::LoweredPackage, diag::Reported> lowered_result =
      lowering::lower_package(std::move(checked_result).unwrap(),
                              ir::PointerWidth::W64, "x86_64", f.ast, f.strings,
                              f.bag);
  CHECK(lowered_result.is_ok());
  if (lowered_result.is_err() || f.bag.has_errors()) {
    return;
  }
  const lowering::LoweredPackage& lowered = lowered_result.value();
  const usize chain_count = lowered.specialization_traces.size();
  CHECK(chain_count >= 1);
  if (chain_count < 1) {
    return;
  }
  // The one chain spells the call site in main.
  const std::vector<diag::Span>& chain = lowered.specialization_traces[0];
  CHECK(chain.size() == 1);
  if (chain.size() != 1) {
    return;
  }
  const std::optional<std::string_view> bytes = f.sources.bytes(chain[0].file);
  CHECK(bytes.has_value());
  if (!bytes.has_value()) {
    return;
  }
  CHECK(bytes->substr(chain[0].offset, chain[0].length) == "consume(1u8)");

  (void)check_borrows(lowered, f.bag, f.strings);
  CHECK(f.bag.has_errors());
  const diag::Diagnostic* use_after_move = nullptr;
  for (u32 i = 0; i < f.bag.size(); ++i) {
    const diag::Diagnostic* const diag = f.bag.at(i);
    if (diag != nullptr &&
        diag->message.find("Use of moved") != std::string_view::npos) {
      use_after_move = diag;
    }
  }
  CHECK(use_after_move != nullptr);
  if (use_after_move == nullptr) {
    return;
  }
  bool instantiated = false;
  for (u32 j = 0; j < use_after_move->related_count; ++j) {
    const diag::Annotation& label = use_after_move->related[j];
    if (label.role == diag::AnnotationRole::Evaluation &&
        label.message == "instantiated here" &&
        label.origin.kind == diag::OriginKind::Text &&
        label.origin.storage.text.has_range &&
        label.origin.storage.text.offset == chain[0].offset &&
        label.origin.storage.text.length == chain[0].length) {
      instantiated = true;
    }
  }
  CHECK(instantiated);
}

}  // namespace borrow
