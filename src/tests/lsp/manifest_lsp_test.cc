// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <optional>
#include <string>
#include <string_view>

#include "doctest/doctest.h"
#include "lsp/document.h"
#include "lsp/manifest.h"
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

bool has_finding(const text::JsonValue& diagnostics,
                 const std::string& message_part) {
  for (const text::JsonValue& item : diagnostics.as_array()) {
    const text::JsonValue* message = item.find("message");
    if (message != nullptr &&
        message->as_string().find(message_part) != std::string::npos) {
      return true;
    }
  }
  return false;
}

Document manifest_document_with(std::string_view bytes) {
  return Document("file:///pkg/alcy.toml", "toml", 1, std::string(bytes));
}

}  // namespace

TEST_CASE("A manifest is a manifest document; a source file is not") {
  CHECK(manifest_document("file:///pkg/alcy.toml"));
  CHECK(manifest_document("file:///pkg/.alcy/lint.toml"));
  CHECK(manifest_document("file:///pkg/.alcy/profile.toml"));
  CHECK(manifest_document("file:///pkg/.alcy/toolchain.toml"));
  CHECK_FALSE(manifest_document("file:///pkg/main.al"));
  CHECK_FALSE(manifest_document("file:///pkg/other.toml"));
}

TEST_CASE("The manifest parsers report through diagnostics") {
  // A key the manifest does not read stops the parse with its own
  // finding; the structural verdicts follow when the parse stands.
  const Document document = manifest_document_with(
      "[package]\nname = \"hello\"\nversion = \"0.1.0\"\nlicense = \"\"\n"
      "frobnicator = 3\n");
  const text::JsonValue diagnostics = manifest_diagnostics(document);
  CHECK(diagnostics.is_array());
  CHECK(has_finding(diagnostics, "frobnicator"));
}

TEST_CASE("A manifest that misses [modules] says so") {
  const Document document = manifest_document_with(
      "[package]\nname = \"hello\"\nversion = \"0.1.0\"\nlicense = \"\"\n");
  const text::JsonValue diagnostics = manifest_diagnostics(document);
  CHECK(has_finding(diagnostics, "missing [modules] table"));
}

TEST_CASE("A clean manifest reports nothing") {
  const Document document = manifest_document_with(
      "[package]\nname = \"hello\"\nversion = \"0.1.0\"\nlicense = \"\"\n"
      "\n[modules]\ninclude = [\"*\"]\n");
  const text::JsonValue diagnostics = manifest_diagnostics(document);
  CHECK(diagnostics.as_array().empty());
}

TEST_CASE("A suite manifest reads the suite's key surface") {
  const Document document = manifest_document_with(
      "[suite]\nname = \"tools\"\nlicense = \"\"\npackages = [\"cli\"]\n");
  const text::JsonValue diagnostics = manifest_diagnostics(document);
  CHECK(diagnostics.as_array().empty());
}

TEST_CASE("Completion offers the tables a manifest declares") {
  const Document document = manifest_document_with("");
  const text::JsonValue list = manifest_completion(document, Position{0, 0});
  CHECK(find_item(list, "modules") != nullptr);
  CHECK(find_item(list, "dependencies") != nullptr);
  CHECK(find_item(list, "fn") == nullptr);
}

TEST_CASE("Completion offers the keys a table accepts") {
  const Document document = manifest_document_with(
      "[package]\nname = \"hello\"\nversion = \"0.1.0\"\nlicense = \"\"\n");
  const text::JsonValue list = manifest_completion(document, Position{4, 0});
  CHECK(find_item(list, "name") != nullptr);
  CHECK(find_item(list, "targets") != nullptr);
  CHECK(find_item(list, "include") == nullptr);
  // The prefix the buffer holds narrows the list.
  const Document partial = manifest_document_with(
      "[package]\nname = \"hello\"\nversion = \"0.1.0\"\nlicense = \"\"\nna\n");
  const text::JsonValue narrowed = manifest_completion(partial, Position{4, 2});
  CHECK(find_item(narrowed, "name") != nullptr);
  CHECK(find_item(narrowed, "targets") == nullptr);
}

TEST_CASE("Completion offers a dependency entry's keys") {
  const Document document = manifest_document_with(
      "[package]\nname = \"hello\"\nversion = \"0.1.0\"\nlicense = \"\"\n"
      "\n[modules]\ninclude = [\"*\"]\n"
      "\n[dependencies.\"alcy/std/*\"]\n\n[dependencies.vendor]\n");
  const text::JsonValue list = manifest_completion(document, Position{10, 0});
  CHECK(find_item(list, "version") != nullptr);
  CHECK(find_item(list, "path") != nullptr);
  CHECK(find_item(list, "git") != nullptr);
  CHECK(find_item(list, "include") == nullptr);
}

TEST_CASE("Completion offers the values an enumerable key accepts") {
  const Document toolchain("file:///pkg/.alcy/toolchain.toml", "toml", 1,
                           "freestanding = \n");
  const text::JsonValue list = manifest_completion(toolchain, Position{0, 15});
  CHECK(find_item(list, "true") != nullptr);
  CHECK(find_item(list, "false") != nullptr);
  CHECK(find_item(list, "linker") == nullptr);
}

TEST_CASE("Completion offers the lint rules by their ids") {
  const Document lint("file:///pkg/.alcy/lint.toml", "toml", 1,
                      "[rules]\nun\n");
  const text::JsonValue list = manifest_completion(lint, Position{1, 2});
  CHECK(find_item(list, "unused-import") != nullptr);
  CHECK(find_item(list, "unused-variable") != nullptr);
}

TEST_CASE("Hover documents the key under the cursor") {
  const Document document = manifest_document_with(
      "[package]\nname = \"hello\"\nversion = \"0.1.0\"\nlicense = \"\"\n"
      "\n[modules]\ninclude = [\"*\"]\n");
  const std::optional<std::string> markdown =
      manifest_hover(document, Position{6, 3});
  CHECK(markdown.has_value());
  if (markdown.has_value()) {
    CHECK(markdown->find("module paths") != std::string::npos);
  }
  CHECK(manifest_hover(document, Position{1, 2}).has_value());
  // A key no table accepts answers nothing.
  const Document stranger = manifest_document_with(
      "[package]\nname = \"hello\"\nversion = \"0.1.0\"\nlicense = \"\"\n"
      "\n[modules]\ninclude = [\"*\"]\nmystery = 1\n");
  CHECK_FALSE(manifest_hover(stranger, Position{7, 2}).has_value());
}

TEST_CASE("Hover documents the table header the cursor sits on") {
  const Document document = manifest_document_with(
      "[package]\nname = \"hello\"\nversion = \"0.1.0\"\nlicense = \"\"\n"
      "\n[modules]\ninclude = [\"*\"]\n");
  const std::optional<std::string> markdown =
      manifest_hover(document, Position{5, 4});
  CHECK(markdown.has_value());
  if (markdown.has_value()) {
    CHECK(markdown->find("[modules]") != std::string::npos);
  }
}

}  // namespace lsp
