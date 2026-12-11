// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "lsp/server.h"

#include <string>
#include <string_view>

#include "doctest/doctest.h"
#include "fpag/base/numeric.h"
#include "lsp/diagnostics.h"
#include "lsp/document.h"
#include "lsp/formatting.h"
#include "lsp/frame.h"
#include "lsp/transport.h"
#include "text/json.h"

#if !defined(_WIN32)
#include <unistd.h>
#endif

namespace lsp {

#if !defined(_WIN32)

namespace {

std::string read_all(i32 fd) {
  std::string out;
  char buffer[4096];
  for (;;) {
    const isize count = ::read(fd, buffer, sizeof(buffer));
    if (count <= 0) {
      break;
    }
    out.append(buffer, static_cast<usize>(count));
  }
  return out;
}

// Feeds \`requests\` to a server and returns everything it wrote. The
// input is closed first, so the server sees end of input after the last
// message.
std::string serve(const std::string& requests, i32* exit_code) {
  i32 input[2];
  i32 output[2];
  CHECK(::pipe(input) == 0);
  CHECK(::pipe(output) == 0);
  CHECK(::write(input[1], requests.data(), requests.size()) ==
        static_cast<isize>(requests.size()));
  ::close(input[1]);

  Transport transport(
      Channel{Channel::Kind::Fds, input[0], output[1], nullptr});
  Server server(transport);
  *exit_code = server.run();

  ::close(output[1]);
  const std::string response = read_all(output[0]);
  ::close(output[0]);
  ::close(input[0]);
  return response;
}

// One request frame; `params` is the wire spelling, empty for none.
void append_request(std::string& requests,
                    i32 id,
                    std::string_view method,
                    std::string_view params = "") {
  std::string payload = "{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) +
                        ",\"method\":\"" + std::string(method) + "\"";
  if (!params.empty()) {
    payload += ",\"params\":";
    payload += params;
  }
  payload += '}';
  append_frame(requests, payload);
}

void append_note(std::string& requests,
                 std::string_view method,
                 std::string_view params) {
  append_frame(requests, "{\"jsonrpc\":\"2.0\",\"method\":\"" +
                             std::string(method) +
                             "\",\"params\":" + std::string(params) + "}");
}

usize occurrences_of(const std::string& text, std::string_view needle) {
  usize count = 0;
  usize at = 0;
  while ((at = text.find(needle, at)) != std::string::npos) {
    ++count;
    at += needle.size();
  }
  return count;
}

}  // namespace

TEST_CASE("The server answers initialize and exits cleanly on shutdown") {
  std::string requests;
  append_frame(requests,
               R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
  append_frame(requests,
               R"({"jsonrpc":"2.0","method":"initialized","params":{}})");
  append_frame(requests,
               R"({"jsonrpc":"2.0","id":2,"method":"shutdown","params":null})");
  append_frame(requests, R"({"jsonrpc":"2.0","method":"exit"})");

  i32 exit_code = -1;
  const std::string response = serve(requests, &exit_code);

  CHECK(exit_code == 0);
  CHECK(response.find(R"("id":1)") != std::string::npos);
  CHECK(response.find(R"("capabilities")") != std::string::npos);
  CHECK(response.find(R"("id":2)") != std::string::npos);
}

TEST_CASE("The server answers a cancelled request with RequestCancelled") {
  std::string requests;
  append_frame(requests,
               R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
  append_frame(requests,
               R"({"jsonrpc":"2.0","method":"initialized","params":{}})");
  append_frame(requests, R"({"jsonrpc":"2.0","method":"$/cancelRequest",)"
                         R"("params":{"id":5}})");
  append_frame(
      requests,
      R"({"jsonrpc":"2.0","id":5,"method":"textDocument/documentSymbol",)"
      R"("params":{"textDocument":{"uri":"file:///main.al"}}})");
  append_frame(requests,
               R"({"jsonrpc":"2.0","id":2,"method":"shutdown","params":null})");
  append_frame(requests, R"({"jsonrpc":"2.0","method":"exit"})");

  i32 exit_code = -1;
  const std::string response = serve(requests, &exit_code);

  CHECK(response.find("-32800") != std::string::npos);
  CHECK(response.find(R"("id":5)") != std::string::npos);
}

TEST_CASE("A late cancel does not reject a reused request id") {
  std::string requests;
  append_frame(requests,
               R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
  append_frame(requests,
               R"({"jsonrpc":"2.0","method":"initialized","params":{}})");
  // The response to id 1 is long gone by the time this arrives.
  append_frame(requests, R"({"jsonrpc":"2.0","method":"$/cancelRequest",)"
                         R"("params":{"id":1}})");
  append_frame(
      requests,
      R"({"jsonrpc":"2.0","id":1,"method":"textDocument/documentSymbol",)"
      R"("params":{"textDocument":{"uri":"file:///main.al"}}})");
  append_frame(requests,
               R"({"jsonrpc":"2.0","id":2,"method":"shutdown","params":null})");
  append_frame(requests, R"({"jsonrpc":"2.0","method":"exit"})");

  i32 exit_code = -1;
  const std::string response = serve(requests, &exit_code);

  CHECK(response.find("-32800") == std::string::npos);
  CHECK(response.find(R"("id":1,"result")") != std::string::npos);
}

TEST_CASE("The server refuses a request before initialize") {
  std::string requests;
  append_frame(requests,
               R"({"jsonrpc":"2.0","id":7,"method":"shutdown","params":null})");
  append_frame(requests, R"({"jsonrpc":"2.0","method":"exit"})");

  i32 exit_code = -1;
  const std::string response = serve(requests, &exit_code);

  // No shutdown was accepted, so exit is an abnormal one.
  CHECK(exit_code == 1);
  CHECK(response.find("-32002") != std::string::npos);
}

TEST_CASE("The server publishes diagnostics when a document opens") {
  std::string requests;
  append_frame(requests,
               R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
  append_frame(
      requests,
      R"({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":"file:///broken.al","languageId":"alcy","version":1,"text":"fn main( -> i32 {\n}\n"}}})");
  append_frame(requests,
               R"({"jsonrpc":"2.0","id":2,"method":"shutdown","params":null})");
  append_frame(requests, R"({"jsonrpc":"2.0","method":"exit"})");

  i32 exit_code = -1;
  const std::string response = serve(requests, &exit_code);

  CHECK(exit_code == 0);
  CHECK(response.find("textDocument/publishDiagnostics") != std::string::npos);
  CHECK(response.find(R"("severity")") != std::string::npos);
}

TEST_CASE("malformed frames are parse errors and responses are ignored") {
  std::string requests;
  append_frame(requests, "{not json");
  append_frame(requests, "[1, 2]");
  append_frame(requests, R"({"jsonrpc":"2.0","id":99,"result":null})");
  append_request(requests, 1, "initialize", "{}");
  append_note(requests, "initialized", "{}");
  append_request(requests, 2, "shutdown", "null");
  append_frame(requests, R"({"jsonrpc":"2.0","method":"exit"})");

  i32 exit_code = -1;
  const std::string response = serve(requests, &exit_code);

  CHECK(exit_code == 0);
  CHECK(response.find(R"("code":-32700)") != std::string::npos);
  CHECK(response.find(R"("code":-32600)") != std::string::npos);
  CHECK(response.find(R"("id":99)") == std::string::npos);
}

TEST_CASE("a second initialize and a post-shutdown request are refused") {
  std::string requests;
  append_request(requests, 1, "initialize", "{}");
  append_request(requests, 2, "initialize", "{}");
  append_request(requests, 3, "shutdown", "null");
  append_request(requests, 4, "textDocument/formatting",
                 R"({"textDocument":{"uri":"file:///main.al"}})");
  append_frame(requests, R"({"jsonrpc":"2.0","method":"exit"})");

  i32 exit_code = -1;
  const std::string response = serve(requests, &exit_code);

  CHECK(exit_code == 0);
  CHECK(response.find(R"("id":2,"error":{"code":-32600)") != std::string::npos);
  CHECK(response.find("already initialized") != std::string::npos);
  CHECK(response.find(R"("id":4,"error":{"code":-32600)") != std::string::npos);
  CHECK(response.find("shutting down") != std::string::npos);
}

TEST_CASE("unknown, methodless and paramsless requests are refused") {
  std::string requests;
  append_request(requests, 1, "initialize", "{}");
  append_note(requests, "initialized", "{}");
  append_request(requests, 8, "textDocument/nope", "{}");
  append_frame(requests, R"({"jsonrpc":"2.0","id":9})");
  append_request(requests, 10, "textDocument/formatting");
  append_request(requests, 11, "textDocument/definition", "null");
  append_request(requests, 12, "textDocument/hover", "[]");
  append_request(requests, 13, "shutdown", "null");
  append_frame(requests, R"({"jsonrpc":"2.0","method":"exit"})");

  i32 exit_code = -1;
  const std::string response = serve(requests, &exit_code);

  CHECK(exit_code == 0);
  CHECK(response.find(R"("id":8,"error":{"code":-32601)") != std::string::npos);
  CHECK(response.find(R"("id":9,"error":{"code":-32600)") != std::string::npos);
  CHECK(response.find("request has no method") != std::string::npos);
  CHECK(response.find(R"("id":10,"error":{"code":-32600)") !=
        std::string::npos);
  CHECK(response.find("formatting needs params") != std::string::npos);
  CHECK(response.find(R"("id":11,"error":{"code":-32600)") !=
        std::string::npos);
  CHECK(response.find("navigation needs params") != std::string::npos);
  CHECK(response.find(R"("id":12,"error":{"code":-32600)") !=
        std::string::npos);
}

TEST_CASE("utf-8 is negotiated when the client offers it") {
  std::string requests;
  append_request(
      requests, 1, "initialize",
      R"({"capabilities":{"general":{"positionEncoding":["utf-8"]}}})");
  append_note(requests, "initialized", "{}");
  append_request(requests, 2, "shutdown", "null");
  append_frame(requests, R"({"jsonrpc":"2.0","method":"exit"})");

  i32 exit_code = -1;
  const std::string response = serve(requests, &exit_code);

  CHECK(response.find(R"("positionEncoding":"utf-8")") != std::string::npos);
  CHECK(response.find("client/registerCapability") == std::string::npos);
}

TEST_CASE("watched files register only when the client offers them") {
  std::string requests;
  append_request(
      requests, 1, "initialize",
      R"({"capabilities":{"workspace":{"didChangeWatchedFiles":{"dynamicRegistration":true}}}})");
  append_note(requests, "initialized", "{}");
  append_request(requests, 2, "shutdown", "null");
  append_frame(requests, R"({"jsonrpc":"2.0","method":"exit"})");

  i32 exit_code = -1;
  const std::string response = serve(requests, &exit_code);

  CHECK(response.find("client/registerCapability") != std::string::npos);
  CHECK(response.find("alcy-watched-files") != std::string::npos);
}

TEST_CASE("the server answers the document requests over one session") {
  // The buffers check_lsp.py drives, in the same shapes.
  const char* nav_text =
      "fn id(x: i32) -> i32 {\\n  ret x\\n}\\nfn main() -> i32 {\\n  ret "
      "id(1)\\n}\\n";
  const char* type_text =
      "struct Point {\\n  x: i32,\\n}\\n\\nfn take(p: Point) -> i32 {\\n  "
      "ret p.x\\n}\\n";
  const char* spec_text =
      "struct Tag {\\n  n: i32,\\n}\\nspec Shown {\\n  fn show(self: "
      "&Self) -> i32;\\n}\\nimpl Shown for Tag {\\n  fn show(self: &Self) "
      "-> i32 {\\n    ret self.n\\n  }\\n}\\nfn call_it(t: &Tag) -> i32 "
      "{\\n  ret t.show()\\n}\\n";

  std::string requests;
  append_request(requests, 1, "initialize", "{}");
  append_note(requests, "initialized", "{}");
  append_note(requests, "textDocument/didOpen",
              "{\"textDocument\":{\"uri\":\"file:///main.al\","
              "\"languageId\":\"alcy\",\"version\":1,"
              "\"text\":\"struct  Point{x:i32}\"}}");
  append_note(requests, "textDocument/didOpen",
              "{\"textDocument\":{\"uri\":\"file:///broken.al\","
              "\"languageId\":\"alcy\",\"version\":1,"
              "\"text\":\"fn main( -> i32 {\\n}\\n\"}}");
  append_note(requests, "textDocument/didOpen",
              "{\"textDocument\":{\"uri\":\"file:///nav.al\","
              "\"languageId\":\"alcy\",\"version\":1,"
              "\"text\":\"" +
                  std::string(nav_text) + "\"}}");
  append_note(requests, "textDocument/didOpen",
              "{\"textDocument\":{\"uri\":\"file:///type.al\","
              "\"languageId\":\"alcy\",\"version\":1,"
              "\"text\":\"" +
                  std::string(type_text) + "\"}}");
  append_note(requests, "textDocument/didOpen",
              "{\"textDocument\":{\"uri\":\"file:///spec.al\","
              "\"languageId\":\"alcy\",\"version\":1,"
              "\"text\":\"" +
                  std::string(spec_text) + "\"}}");

  const auto at = [](std::string_view uri, i32 line, i32 character) {
    return "{\"textDocument\":{\"uri\":\"" + std::string(uri) +
           "\"},\"position\":{\"line\":" + std::to_string(line) +
           ",\"character\":" + std::to_string(character) + "}}";
  };
  const auto doc = [](std::string_view uri) {
    return "{\"textDocument\":{\"uri\":\"" + std::string(uri) + "\"}}";
  };

  append_request(requests, 10, "textDocument/formatting",
                 "{\"textDocument\":{\"uri\":\"file:///main.al\"},"
                 "\"options\":{\"tabSize\":2,\"insertSpaces\":true}}");
  append_request(requests, 11, "textDocument/rangeFormatting",
                 "{\"textDocument\":{\"uri\":\"file:///main.al\"},"
                 "\"range\":{\"start\":{\"line\":0,\"character\":0},"
                 "\"end\":{\"line\":0,\"character\":8}},"
                 "\"options\":{\"tabSize\":2,\"insertSpaces\":true}}");
  append_request(requests, 12, "textDocument/foldingRange",
                 doc("file:///nav.al"));
  append_request(requests, 13, "textDocument/documentSymbol",
                 doc("file:///nav.al"));
  append_request(requests, 14, "textDocument/definition",
                 at("file:///nav.al", 4, 7));
  append_request(requests, 15, "textDocument/references",
                 "{\"textDocument\":{\"uri\":\"file:///nav.al\"},"
                 "\"position\":{\"line\":0,\"character\":4},"
                 "\"context\":{\"includeDeclaration\":false}}");
  append_request(requests, 16, "textDocument/typeDefinition",
                 at("file:///type.al", 5, 6));
  append_request(requests, 17, "textDocument/implementation",
                 at("file:///spec.al", 4, 6));
  append_request(requests, 18, "textDocument/hover",
                 at("file:///main.al", 0, 9));
  append_request(requests, 19, "textDocument/completion",
                 at("file:///nav.al", 4, 7));
  append_request(requests, 20, "textDocument/signatureHelp",
                 at("file:///nav.al", 4, 9));
  append_request(requests, 21, "textDocument/semanticTokens/full",
                 doc("file:///main.al"));
  append_request(requests, 22, "textDocument/semanticTokens/range",
                 "{\"textDocument\":{\"uri\":\"file:///nav.al\"},"
                 "\"range\":{\"start\":{\"line\":4,\"character\":0},"
                 "\"end\":{\"line\":4,\"character\":12}}}");
  append_request(requests, 23, "textDocument/selectionRange",
                 "{\"textDocument\":{\"uri\":\"file:///nav.al\"},"
                 "\"positions\":[{\"line\":4,\"character\":7}]}");
  append_request(requests, 24, "textDocument/codeLens", doc("file:///nav.al"));
  append_request(requests, 25, "textDocument/codeAction",
                 "{\"textDocument\":{\"uri\":\"file:///nav.al\"},"
                 "\"range\":{\"start\":{\"line\":3,\"character\":2},"
                 "\"end\":{\"line\":3,\"character\":14}},"
                 "\"context\":{\"diagnostics\":[]}}");
  append_request(requests, 26, "textDocument/inlayHint", doc("file:///nav.al"));
  append_request(requests, 27, "textDocument/prepareRename",
                 at("file:///nav.al", 4, 7));
  append_request(requests, 28, "textDocument/rename",
                 "{\"textDocument\":{\"uri\":\"file:///nav.al\"},"
                 "\"position\":{\"line\":4,\"character\":7},"
                 "\"newName\":\"ident\"}");
  append_request(requests, 29, "textDocument/linkedEditingRange",
                 at("file:///nav.al", 4, 7));
  append_request(requests, 30, "textDocument/documentHighlight",
                 at("file:///nav.al", 4, 7));
  append_request(requests, 31, "textDocument/prepareCallHierarchy",
                 at("file:///nav.al", 4, 7));
  const char* id_item =
      R"({"name":"id","kind":12,"uri":"file:///nav.al",)"
      R"("range":{"start":{"line":0,"character":0},"end":{"line":2,"character":1}},)";
  append_request(
      requests, 32, "callHierarchy/incomingCalls",
      std::string("{\"item\":") + id_item +
          R"("selectionRange":{"start":{"line":0,"character":3},"end":{"line":0,"character":5}},)"
          R"("data":{"nameOffset":3,"nameLength":2,"rangeOffset":0,"rangeLength":32}}})");
  append_request(
      requests, 33, "callHierarchy/outgoingCalls",
      std::string("{\"item\":") + id_item +
          R"("selectionRange":{"start":{"line":0,"character":3},"end":{"line":0,"character":5}},)"
          R"("data":{"nameOffset":3,"nameLength":2,"rangeOffset":0,"rangeLength":32}}})");
  append_request(requests, 34, "textDocument/prepareTypeHierarchy",
                 at("file:///spec.al", 0, 8));
  const char* tag_item =
      R"({"name":"Tag","kind":23,"uri":"file:///spec.al",)"
      R"("range":{"start":{"line":0,"character":0},"end":{"line":2,"character":1}},)";
  append_request(
      requests, 35, "typeHierarchy/supertypes",
      std::string("{\"item\":") + tag_item +
          R"("selectionRange":{"start":{"line":0,"character":7},"end":{"line":0,"character":10}},)"
          R"("data":{"nameOffset":7,"nameLength":3}}})");
  append_request(
      requests, 36, "typeHierarchy/subtypes",
      std::string("{\"item\":") + tag_item +
          R"("selectionRange":{"start":{"line":0,"character":7},"end":{"line":0,"character":10}},)"
          R"("data":{"nameOffset":7,"nameLength":3}}})");
  append_request(requests, 37, "workspace/symbol", R"({"query":"Point"})");
  append_request(requests, 38, "workspace/diagnostic", "{}");
  append_request(requests, 39, "textDocument/diagnostic",
                 "{\"textDocument\":{\"uri\":\"file:///broken.al\"},"
                 "\"previousResultId\":\"0\"}");
  append_request(requests, 40, "textDocument/semanticTokens/full/delta",
                 "{\"textDocument\":{\"uri\":\"file:///main.al\"},"
                 "\"previousResultId\":\"0\"}");
  append_request(requests, 41, "workspace/willRenameFiles", R"({"files":[]})");
  append_request(requests, 42, "alcy/structLayout",
                 at("file:///main.al", 0, 9));
  append_request(requests, 99, "shutdown", "null");
  append_frame(requests, R"({"jsonrpc":"2.0","method":"exit"})");

  i32 exit_code = -1;
  const std::string response = serve(requests, &exit_code);

  CHECK(exit_code == 0);
  for (i32 id = 10; id <= 42; ++id) {
    const std::string answered = "\"id\":" + std::to_string(id) + ",\"result\"";
    INFO("request id ", id);
    CHECK(response.find(answered) != std::string::npos);
  }
  // The answers carry their payloads, not just a null result.
  CHECK(response.find(R"("name":"id")") != std::string::npos);
  CHECK(response.find("file:///nav.al") != std::string::npos);
  CHECK(response.find("newText") != std::string::npos);
}

TEST_CASE("edits and closes republish diagnostics over one session") {
  std::string requests;
  append_request(requests, 1, "initialize", "{}");
  append_note(requests, "initialized", "{}");
  append_note(requests, "textDocument/didOpen",
              "{\"textDocument\":{\"uri\":\"file:///nav.al\","
              "\"languageId\":\"alcy\",\"version\":1,"
              "\"text\":\"fn id(x: i32) -> i32 {\\n  ret x\\n}\\n\"}}");
  append_note(requests, "textDocument/didChange",
              "{\"textDocument\":{\"uri\":\"file:///nav.al\",\"version\":2},"
              "\"contentChanges\":[{\"text\":\"fn main( -> i32 {\\n}\\n\"}]}");
  append_note(requests, "workspace/didChangeWatchedFiles",
              R"({"changes":[{"uri":"file:///nav.al","type":2}]})");
  append_note(requests, "workspace/didRenameFiles", R"({"files":[]})");
  append_note(requests, "textDocument/didClose",
              R"({"textDocument":{"uri":"file:///nav.al"}})");
  append_request(requests, 2, "shutdown", "null");
  append_frame(requests, R"({"jsonrpc":"2.0","method":"exit"})");

  i32 exit_code = -1;
  const std::string response = serve(requests, &exit_code);

  CHECK(exit_code == 0);
  // Open and the breaking edit each publish; close publishes empty.
  CHECK(occurrences_of(response, "textDocument/publishDiagnostics") >= 2);
  CHECK(response.find(R"("diagnostics":[])") != std::string::npos);
}

#endif

TEST_CASE("A clean buffer reports nothing and a broken one reports") {
  const Document clean("file:///clean.al", "alcy", 1,
                       "struct Point { x: i32 }");
  const text::JsonValue empty = document_diagnostics(clean);
  CHECK(empty.is_array());
  CHECK(empty.as_array().empty());

  const Document broken("file:///broken.al", "alcy", 1,
                        "fn main( -> i32 {\n}\n");
  const text::JsonValue reported = document_diagnostics(broken);
  CHECK(reported.is_array());
  CHECK(!reported.as_array().empty());
}

TEST_CASE("A lint finding is published as a diagnostic") {
  const Document document("file:///main.al", "alcy", 1,
                          "fn main() -> i32 {\n  unused := 1\n  ret 0\n}\n");
  const text::JsonValue diagnostics = document_diagnostics(document);
  CHECK(diagnostics.is_array());
  CHECK(!diagnostics.as_array().empty());
}

TEST_CASE("Formatting replaces a buffer that is not canonical") {
  const Document document("file:///point.al", "alcy", 1,
                          "struct  Point{x:i32}");
  const text::JsonValue edits = document_formatting(document);
  CHECK(edits.is_array());
  CHECK(!edits.as_array().empty());
}

}  // namespace lsp
