// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <optional>
#include <string>
#include <string_view>

#include "doctest/doctest.h"
#include "i18n/language.h"
#include "lsp/attribute.h"
#include "lsp/document.h"
#include "pipeline/pipeline_context.h"
#include "text/json.h"

namespace lsp {

namespace {

const text::JsonValue* find_item(const text::JsonValue& list,
                                 const std::string& label) {
  const text::JsonValue* items = list.find("items");
  if (items == nullptr) {
    return nullptr;
  }
  for (const text::JsonValue& item : items->as_array()) {
    const text::JsonValue* name = item.find("label");
    if (name != nullptr && name->as_string() == label) {
      return &item;
    }
  }
  return nullptr;
}

bool offers(const std::string_view source,
            u32 line,
            u32 character,
            const std::string& label) {
  const Document document("file:///main.al", "alcy", 1, std::string(source));
  const text::JsonValue list =
      attribute_completion(document, Position{line, character});
  return find_item(list, label) != nullptr;
}

}  // namespace

TEST_CASE("Completion at the bracket offers the attribute names") {
  const std::string_view source = "#[\nfn main() -> i32 {\n  ret 0\n}\n";
  CHECK(offers(source, 0, 2, "when"));
  CHECK(offers(source, 0, 2, "layout"));
  CHECK(offers(source, 0, 2, "fn") == false);
  // A partial name narrows the list.
  const std::string_view partial = "#[wh\nfn main() -> i32 {\n  ret 0\n}\n";
  CHECK(offers(partial, 0, 4, "when"));
  CHECK(offers(partial, 0, 4, "layout") == false);
}

TEST_CASE("Completion inside a gate offers the descriptor") {
  const std::string_view source = "#[when()\nfn main() -> i32 {\n  ret 0\n}\n";
  CHECK(offers(source, 0, 7, "target"));
  CHECK(offers(source, 0, 7, "testing"));
}

TEST_CASE("Completion after target. offers the descriptor's keys") {
  const std::string_view source =
      "#[when(target.)]\nfn main() -> i32 {\n  ret 0\n}\n";
  CHECK(offers(source, 0, 13, "os"));
  CHECK(offers(source, 0, 13, "arch"));
  CHECK(offers(source, 0, 13, "has"));
  CHECK(offers(source, 0, 13, "testing") == false);
}

TEST_CASE("Completion inside a comparison offers the key's values") {
  const std::string_view source =
      "#[when(target.os == \"\")]\nfn main() -> i32 {\n  ret 0\n}\n";
  // The cursor on either quote of the value: the comparison's key is
  // what the position completes against.
  CHECK(offers(source, 0, 20, "linux"));
  CHECK(offers(source, 0, 21, "wasi"));
  CHECK(offers(source, 0, 13, "linux") == false);
}

TEST_CASE("Completion inside target.has offers the feature names") {
  const std::string_view source =
      "#[when(target.has(\"\"))]\nfn main() -> i32 {\n  ret 0\n}\n";
  CHECK(offers(source, 0, 19, "sse2"));
  CHECK(offers(source, 0, 18, "avx2"));
}

TEST_CASE("Completion inside allow offers the lint rule ids") {
  const std::string_view source =
      "#[allow(\"\")]\nfn main() -> i32 {\n  ret 0\n}\n";
  CHECK(offers(source, 0, 9, "unused-import"));
  CHECK(offers(source, 0, 9, "unused-variable"));
}

TEST_CASE("Completion inside layout and inline offers their settings") {
  const std::string_view layout = "#[layout()]\nstruct S { x: i32 }\n";
  CHECK(offers(layout, 0, 9, "min_align"));
  CHECK(offers(layout, 0, 9, "tag_size"));
  const std::string_view inline_attr =
      "#[inline()]\nfn f() -> i32 {\n  ret 0\n}\n";
  CHECK(offers(inline_attr, 0, 9, "always"));
  CHECK(offers(inline_attr, 0, 9, "never"));
}

TEST_CASE("Hover on a closed gate answers with this build's verdict") {
  const Document document(
      "file:///main.al", "alcy", 1,
      "#[when(target.os == \"linux\")]\nfn main() -> i32 {\n  ret 0\n}\n");
  pipeline::PipelineContext context{i18n::Language::EnUs};
  const std::optional<std::string> markdown =
      attribute_hover(document, context, Position{0, 6});
  CHECK(markdown.has_value());
  if (markdown.has_value()) {
    // The analysis builds for this host, whose gate the source names.
    CHECK(markdown->find("keeps the gated item") != std::string::npos);
  }
}

TEST_CASE("Hover on an attribute documents it") {
  const Document document(
      "file:///main.al", "alcy", 1,
      "#[allow(\"unused-import\", reason = \"x\")]\nfn main() -> i32 {\n"
      "  ret 0\n}\n");
  pipeline::PipelineContext context{i18n::Language::EnUs};
  const std::optional<std::string> markdown =
      attribute_hover(document, context, Position{0, 4});
  CHECK(markdown.has_value());
  if (markdown.has_value()) {
    CHECK(markdown->find("allow level") != std::string::npos);
  }
}

TEST_CASE("A cursor outside an attribute answers nothing") {
  const Document document("file:///main.al", "alcy", 1,
                          "fn main() -> i32 {\n  ret 0\n}\n");
  pipeline::PipelineContext context{i18n::Language::EnUs};
  CHECK_FALSE(attribute_hover(document, context, Position{1, 2}).has_value());
  const text::JsonValue list = attribute_completion(document, Position{1, 2});
  CHECK(list.find("items")->as_array().empty());
}

TEST_CASE("DEBUG dotted completion") {
  const Document document("file:///main.al", "alcy", 1,
                          "#[when(target.)]\nfn main() -> i32 {\n  ret 0\n}\n");
  const text::JsonValue list = attribute_completion(document, Position{0, 13});
  const text::JsonValue* items = list.find("items");
  std::string labels;
  if (items != nullptr) {
    for (const text::JsonValue& item : items->as_array()) {
      labels += item.find("label")->as_string();
      labels.push_back(',');
    }
  }
  MESSAGE("labels=" << labels);
  MESSAGE("in_attribute(13)=" << (in_attribute(document.text(), 13) ? "yes"
                                                                    : "no"));
  MESSAGE("in_attribute(14)=" << (in_attribute(document.text(), 14) ? "yes"
                                                                    : "no"));
  MESSAGE(
      "in_attribute(3)=" << (in_attribute(document.text(), 3) ? "yes" : "no"));
  CHECK(labels.find("os") != std::string::npos);
}

}  // namespace lsp
