// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <optional>
#include <string>
#include <string_view>

#include "doctest/doctest.h"
#include "fpag/io/temp_dir.h"
#include "lsp/document.h"
#include "lsp/manifest.h"
#include "lsp/workspace.h"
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
  DocumentStore documents;
  // A key the manifest does not read stops the parse with its own
  // finding; the structural verdicts follow when the parse stands.
  const Document document = manifest_document_with(
      "[package]\nname = \"hello\"\nversion = \"0.1.0\"\nlicense = \"\"\n"
      "frobnicator = 3\n");
  const text::JsonValue diagnostics = manifest_diagnostics(document, documents);
  CHECK(diagnostics.is_array());
  CHECK(has_finding(diagnostics, "frobnicator"));
}

TEST_CASE("A manifest that misses [modules] says so") {
  DocumentStore documents;
  const Document document = manifest_document_with(
      "[package]\nname = \"hello\"\nversion = \"0.1.0\"\nlicense = \"\"\n");
  const text::JsonValue diagnostics = manifest_diagnostics(document, documents);
  CHECK(has_finding(diagnostics, "missing [modules] table"));
}

TEST_CASE("A clean manifest reports nothing") {
  DocumentStore documents;
  const Document document = manifest_document_with(
      "[package]\nname = \"hello\"\nversion = \"0.1.0\"\nlicense = \"\"\n"
      "\n[modules]\ninclude = [\"*\"]\n");
  const text::JsonValue diagnostics = manifest_diagnostics(document, documents);
  CHECK(diagnostics.as_array().empty());
}

TEST_CASE("A project manifest reads the project's key surface") {
  DocumentStore documents;
  const Document document = manifest_document_with(
      "[project]\nname = \"tools\"\nlicense = \"\"\npackages = [\"cli\"]\n");
  const text::JsonValue diagnostics = manifest_diagnostics(document, documents);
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

TEST_CASE("The selection the compiler runs reports a missing include") {
  io::TempDir dir = io::TempDir::create_unique("alcy_lsp_manifest_ghost_");
  const std::string root = std::string(dir.join("proj"));
  CHECK(dir.write_file("proj/main.al", "fn main() -> i32 {\n  ret 0\n}\n"));
  DocumentStore documents;
  const Document document(
      workspace::path_to_uri(root + "/alcy.toml"), "toml", 1,
      "[package]\nname = \"p\"\nversion = \"0.1.0\"\nlicense = \"\"\n"
      "\n[modules]\ninclude = [\"main\", \"ghost\"]\n"
      "\n[[bin]]\npath = \"main.al\"\n");
  const text::JsonValue diagnostics = manifest_diagnostics(document, documents);
  CHECK(has_finding(diagnostics, "ghost"));
  CHECK(has_finding(diagnostics, "has no file"));
}

TEST_CASE("An include whose file is an open buffer is not missing") {
  io::TempDir dir = io::TempDir::create_unique("alcy_lsp_manifest_open_");
  const std::string root = std::string(dir.join("proj"));
  CHECK(dir.write_file("proj/main.al", "fn main() -> i32 {\n  ret 0\n}\n"));
  DocumentStore documents;
  const std::string ghost_uri = workspace::path_to_uri(root + "/ghost.al");
  documents.open(ghost_uri, "alcy", 1, "fn ghost() -> i32 {\n  ret 0\n}\n");
  const Document document(
      workspace::path_to_uri(root + "/alcy.toml"), "toml", 1,
      "[package]\nname = \"p\"\nversion = \"0.1.0\"\nlicense = \"\"\n"
      "\n[modules]\ninclude = [\"main\", \"ghost\"]\n"
      "\n[[bin]]\npath = \"main.al\"\n");
  const text::JsonValue diagnostics = manifest_diagnostics(document, documents);
  CHECK(diagnostics.as_array().empty());
}

TEST_CASE("A file nothing selected is reported in the manifest") {
  io::TempDir dir = io::TempDir::create_unique("alcy_lsp_manifest_extra_");
  const std::string root = std::string(dir.join("proj"));
  CHECK(dir.write_file("proj/main.al", "fn main() -> i32 {\n  ret 0\n}\n"));
  CHECK(dir.write_file("proj/stray.al", "fn stray() -> i32 {\n  ret 0\n}\n"));
  DocumentStore documents;
  const Document document(
      workspace::path_to_uri(root + "/alcy.toml"), "toml", 1,
      "[package]\nname = \"p\"\nversion = \"0.1.0\"\nlicense = \"\"\n"
      "\n[modules]\ninclude = [\"main\"]\n"
      "\n[[bin]]\npath = \"main.al\"\n");
  const text::JsonValue diagnostics = manifest_diagnostics(document, documents);
  CHECK(has_finding(diagnostics, "stray"));
  CHECK(has_finding(diagnostics, "not in [modules]"));
}

}  // namespace lsp
