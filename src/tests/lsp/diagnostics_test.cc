// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "lsp/diagnostics.h"

#include <string_view>
#include <vector>

#include "doctest/doctest.h"
#include "lsp/document.h"
#include "text/json.h"

namespace lsp {

TEST_CASE("A finding whose repair is deletion carries the Unnecessary tag") {
  const Document document("file:///main.al", "alcy", 1,
                          "use std::core::all\nuse std::core::all\n\nfn main() "
                          "-> i32 {\n  unused := 7\n"
                          "  ret 0\n}\n");
  const text::JsonValue report = document_diagnostic_report(document);
  const text::JsonValue* items = report.find("items");
  CHECK(items != nullptr);
  if (items == nullptr) {
    return;
  }
  bool repeated = false;
  bool unused_variable = false;
  for (const text::JsonValue& item : items->as_array()) {
    const text::JsonValue* code = item.find("code");
    const text::JsonValue* tags = item.find("tags");
    if (code == nullptr || tags == nullptr) {
      continue;
    }
    const text::JsonValue& tag = tags->as_array().front();
    if (code->as_string() == "WC056") {
      repeated = tag.as_number() == 1.0;
    } else if (code->as_string() == "WL010") {
      unused_variable = tag.as_number() == 1.0;
    }
  }
  CHECK(repeated);
  CHECK(unused_variable);
}

TEST_CASE("A finding that is not a deletion carries no tag") {
  const Document document(
      "file:///main.al", "alcy", 1,
      "fn main() -> i32 {\n  ret all([1i32], [](x: &i32) -> *x > 0i32)\n}\n");
  const text::JsonValue report = document_diagnostic_report(document);
  const text::JsonValue* items = report.find("items");
  CHECK(items != nullptr);
  if (items == nullptr) {
    return;
  }
  bool tagged = false;
  bool inference_error = false;
  for (const text::JsonValue& item : items->as_array()) {
    const text::JsonValue* code = item.find("code");
    if (code == nullptr) {
      continue;
    }
    if (code->as_string() == "EC018") {
      inference_error = true;
      tagged = item.find("tags") != nullptr;
    }
  }
  CHECK(inference_error);
  CHECK(!tagged);
}

TEST_CASE("The pull report wraps the same diagnostics") {
  const Document document("file:///main.al", "alcy", 1,
                          "fn main( -> i32 {\n}\n");
  const text::JsonValue report = document_diagnostic_report(document);
  CHECK(report.is_object());
  const text::JsonValue* kind = report.find("kind");
  CHECK(kind != nullptr);
  if (kind != nullptr) {
    CHECK(kind->as_string() == "full");
  }
  const text::JsonValue* items = report.find("items");
  CHECK(items != nullptr);
  if (items != nullptr) {
    CHECK(!items->as_array().empty());
    bool coded = false;
    for (const text::JsonValue& item : items->as_array()) {
      if (item.find("code") != nullptr) {
        coded = true;
      }
    }
    CHECK(coded);
  }
}

TEST_CASE("Borrow errors reach diagnostics after the single analysis") {
  const Document document(
      "file:///main.al", "alcy", 1,
      "fn main() {\n  x := 1\n  m := &mut x\n  n := &mut x\n"
      "  _ := m\n  _ := n\n}\n");
  const text::JsonValue report = document_diagnostic_report(document);
  const text::JsonValue* items = report.find("items");
  CHECK(items != nullptr);
  if (items != nullptr) {
    bool borrow_error = false;
    for (const text::JsonValue& item : items->as_array()) {
      const text::JsonValue* code = item.find("code");
      if (code != nullptr && code->as_string().starts_with("EF")) {
        borrow_error = true;
      }
    }
    CHECK(borrow_error);
  }
}

TEST_CASE("A labeled finding reaches relatedInformation") {
  const Document document(
      "file:///main.al", "alcy", 1,
      "fn main() -> i32 {\n  while true {\n    break\n  }\n  ret 0\n}\n");
  const text::JsonValue report = document_diagnostic_report(document);
  const text::JsonValue* items = report.find("items");
  CHECK(items != nullptr);
  if (items == nullptr) {
    return;
  }
  bool related = false;
  for (const text::JsonValue& item : items->as_array()) {
    if (item.find("relatedInformation") != nullptr) {
      related = true;
    }
  }
  CHECK(related);
}

TEST_CASE("The workspace report carries one entry per open document") {
  DocumentStore documents;
  documents.open("file:///ok.al", "alcy", 1,
                 "fn main() -> i32 {\n  ret 0\n}\n");
  documents.open("file:///bad.al", "alcy", 1, "fn main( -> i32 {\n}\n");
  const text::JsonValue report = workspace_diagnostic_report(documents);
  const text::JsonValue* items = report.find("items");
  CHECK(items != nullptr);
  if (items == nullptr) {
    return;
  }
  CHECK(items->as_array().size() == 2);
  bool broken = false;
  for (const text::JsonValue& item : items->as_array()) {
    const text::JsonValue* uri = item.find("uri");
    const text::JsonValue* diagnostics = item.find("items");
    if (uri != nullptr && diagnostics != nullptr &&
        uri->as_string() == "file:///bad.al" &&
        !diagnostics->as_array().empty()) {
      broken = true;
    }
  }
  CHECK(broken);
}

TEST_CASE("A repeated pull with the same id is unchanged") {
  DiagnosticsCache cache;
  const Document document("file:///main.al", "alcy", 1,
                          "fn main( -> i32 {\n}\n");
  const text::JsonValue first = cache.pull(document, {});
  CHECK(first.find("kind")->as_string() == "full");
  const std::string_view id = first.find("resultId")->as_string();
  const text::JsonValue second = cache.pull(document, id);
  CHECK(second.find("kind")->as_string() == "unchanged");
  CHECK(second.find("resultId")->as_string() == id);
}

TEST_CASE("A new version pulls a full report again") {
  DiagnosticsCache cache;
  Document document("file:///main.al", "alcy", 1, "fn main( -> i32 {\n}\n");
  const text::JsonValue first = cache.pull(document, {});
  const std::string_view id = first.find("resultId")->as_string();
  const std::vector<ContentChange> changes;
  document.apply(changes, 2);
  const text::JsonValue second = cache.pull(document, id);
  CHECK(second.find("kind")->as_string() == "full");
}

TEST_CASE("A stale id pulls a full report") {
  DiagnosticsCache cache;
  const Document document("file:///main.al", "alcy", 1,
                          "fn main( -> i32 {\n}\n");
  (void)cache.pull(document, {});
  const text::JsonValue second = cache.pull(document, "stale");
  CHECK(second.find("kind")->as_string() == "full");
}

}  // namespace lsp
