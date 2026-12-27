// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "lsp/server.h"

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diag/span.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "lsp/analysis.h"
#include "lsp/analysis_cache.h"
#include "lsp/attribute.h"
#include "lsp/call_hierarchy.h"
#include "lsp/code_actions.h"
#include "lsp/code_lens.h"
#include "lsp/completion.h"
#include "lsp/diagnostics.h"
#include "lsp/document.h"
#include "lsp/folding.h"
#include "lsp/formatting.h"
#include "lsp/highlights.h"
#include "lsp/hover.h"
#include "lsp/inlay_hints.h"
#include "lsp/layout.h"
#include "lsp/manifest.h"
#include "lsp/navigation.h"
#include "lsp/protocol.h"
#include "lsp/rename.h"
#include "lsp/selection.h"
#include "lsp/semantic_tokens.h"
#include "lsp/signature.h"
#include "lsp/symbols.h"
#include "lsp/transport.h"
#include "lsp/type_hierarchy.h"
#include "lsp/will_rename.h"
#include "lsp/workspace_symbols.h"
#include "source/source.h"
#include "text/json.h"

namespace lsp {

namespace {

// JSON-RPC and LSP error codes that cross the wire.
constexpr i32 PARSE_ERROR = -32700;
constexpr i32 INVALID_REQUEST = -32600;
constexpr i32 METHOD_NOT_FOUND = -32601;
constexpr i32 SERVER_NOT_INITIALIZED = -32002;
constexpr i32 INVALID_PARAMS = -32602;
constexpr i32 REQUEST_CANCELLED = -32800;

const text::JsonValue* field(const text::JsonValue& object,
                             std::string_view key) {
  return object.find(key);
}

bool offers(const text::JsonValue& value, std::string_view encoding) {
  if (value.is_string()) {
    return value.as_string() == encoding;
  }
  if (!value.is_array()) {
    return false;
  }
  for (const text::JsonValue& entry : value.as_array()) {
    if (entry.is_string() && entry.as_string() == encoding) {
      return true;
    }
  }
  return false;
}

PositionEncoding negotiate_encoding(const text::JsonValue& params) {
  const text::JsonValue* capabilities = params.find("capabilities");
  if (capabilities == nullptr || !capabilities->is_object()) {
    return PositionEncoding::Utf16;
  }
  const text::JsonValue* offered = nullptr;
  if (const text::JsonValue* general = capabilities->find("general");
      general != nullptr && general->is_object()) {
    offered = general->find("positionEncoding");
  }
  if (offered == nullptr) {
    offered = capabilities->find("positionEncoding");
  }
  if (offered == nullptr) {
    return PositionEncoding::Utf16;
  }
  if (offers(*offered, "utf-16")) {
    return PositionEncoding::Utf16;
  }
  if (offers(*offered, "utf-8")) {
    return PositionEncoding::Utf8;
  }
  return PositionEncoding::Utf16;
}

std::string_view string_field(const text::JsonValue& object,
                              std::string_view key) {
  const text::JsonValue* value = field(object, key);
  return value == nullptr ? std::string_view{} : value->string_or("");
}

i64 int_field(const text::JsonValue& object,
              std::string_view key,
              i64 fallback) {
  const text::JsonValue* value = field(object, key);
  if (value == nullptr || !value->is_number()) {
    return fallback;
  }
  return static_cast<i64>(value->as_number());
}

Position read_position(const text::JsonValue& value) {
  return Position{static_cast<u32>(int_field(value, "line", 0)),
                  static_cast<u32>(int_field(value, "character", 0))};
}

ContentChange read_change(const text::JsonValue& value) {
  ContentChange change;
  change.text = std::string(string_field(value, "text"));
  const text::JsonValue* range = field(value, "range");
  if (range == nullptr || !range->is_object()) {
    return change;
  }
  const text::JsonValue* start = field(*range, "start");
  const text::JsonValue* end = field(*range, "end");
  if (start == nullptr || end == nullptr) {
    return change;
  }
  change.has_range = true;
  change.range = Range{read_position(*start), read_position(*end)};
  return change;
}

text::JsonValue make_string(std::string_view value) {
  return text::JsonValue::make_string(std::string(value));
}

}  // namespace

i32 Server::run() {
  std::string payload;
  while (phase_ != Phase::Exited && transport_.read_message(&payload)) {
    handle(payload);
  }
  // A watched-file notification can be the last frame; flush it before
  // the transport closes so its diagnostics still get published.
  if (watched_files_pending_) {
    flush_watched_files();
  }
  if (transport_.failed()) {
    return 1;
  }
  return exit_code_;
}

void Server::handle(std::string_view payload) {
  if (watched_files_pending_) {
    flush_watched_files();
  }
  base::Result<text::JsonValue, text::JsonError> parsed =
      text::parse_json(payload);
  if (parsed.is_err()) {
    send_error(text::JsonValue{}, PARSE_ERROR, "parse error");
    return;
  }
  const text::JsonValue& message = parsed.value();
  if (!message.is_object()) {
    send_error(text::JsonValue{}, INVALID_REQUEST, "invalid request");
    return;
  }
  if (field(message, "method") == nullptr &&
      (field(message, "result") != nullptr ||
       field(message, "error") != nullptr)) {
    return;
  }
  if (field(message, "id") != nullptr) {
    handle_request(message);
  } else {
    handle_notification(message);
  }
}

void Server::handle_request(const text::JsonValue& message) {
  const text::JsonValue* id = field(message, "id");
  const std::string_view method = string_field(message, "method");
  if (id != nullptr) {
    const std::string key = text::to_json(*id);
    // A client may reuse an id; this request is now the one that id
    // names, so an earlier answer must not suppress its cancellation.
    answered_.erase(key);
    if (cancelled_.contains(key)) {
      cancelled_.erase(key);
      // The server handles one message at a time, so this refuses a
      // request that has not started yet; it cannot interrupt one that
      // is already being answered.
      send_error(*id, REQUEST_CANCELLED, "request cancelled");
      return;
    }
  }
  if (method.empty()) {
    send_error(*id, INVALID_REQUEST, "request has no method");
    return;
  }
  if (method == "initialize") {
    initialize(*id, message);
    return;
  }
  if (phase_ == Phase::Starting) {
    send_error(*id, SERVER_NOT_INITIALIZED, "server not initialized");
    return;
  }
  if (phase_ == Phase::ShuttingDown) {
    send_error(*id, INVALID_REQUEST, "server is shutting down");
    return;
  }
  if (method == "shutdown") {
    shutdown(*id);
    return;
  }
  if (method == "textDocument/formatting") {
    const text::JsonValue* params = field(message, "params");
    if (params == nullptr || !params->is_object()) {
      send_error(*id, INVALID_REQUEST, "formatting needs params");
      return;
    }
    formatting(*id, *params);
    return;
  }
  if (method == "textDocument/rangeFormatting") {
    const text::JsonValue* params = field(message, "params");
    if (params == nullptr || !params->is_object()) {
      send_error(*id, INVALID_REQUEST, "range formatting needs params");
      return;
    }
    range_formatting(*id, *params);
    return;
  }
  if (method == "textDocument/foldingRange") {
    const text::JsonValue* params = field(message, "params");
    if (params == nullptr || !params->is_object()) {
      send_error(*id, INVALID_REQUEST, "foldingRange needs params");
      return;
    }
    folding_range(*id, *params);
    return;
  }
  if (method == "textDocument/documentSymbol") {
    const text::JsonValue* params = field(message, "params");
    if (params == nullptr || !params->is_object()) {
      send_error(*id, INVALID_REQUEST, "documentSymbol needs params");
      return;
    }
    document_symbol(*id, *params);
    return;
  }
  if (method == "textDocument/definition" ||
      method == "textDocument/references") {
    const text::JsonValue* params = field(message, "params");
    if (params == nullptr || !params->is_object()) {
      send_error(*id, INVALID_REQUEST, "navigation needs params");
      return;
    }
    if (method == "textDocument/definition") {
      definition(*id, *params);
    } else {
      references(*id, *params);
    }
    return;
  }
  if (method == "textDocument/typeDefinition") {
    const text::JsonValue* params = field(message, "params");
    if (params == nullptr || !params->is_object()) {
      send_error(*id, INVALID_REQUEST, "typeDefinition needs params");
      return;
    }
    type_definition(*id, *params);
    return;
  }
  if (method == "textDocument/implementation") {
    const text::JsonValue* params = field(message, "params");
    if (params == nullptr || !params->is_object()) {
      send_error(*id, INVALID_REQUEST, "implementation needs params");
      return;
    }
    implementation(*id, *params);
    return;
  }
  if (method == "textDocument/prepareTypeHierarchy") {
    const text::JsonValue* params = field(message, "params");
    if (params == nullptr || !params->is_object()) {
      send_error(*id, INVALID_REQUEST, "prepareTypeHierarchy needs params");
      return;
    }
    type_hierarchy_prepare(*id, *params);
    return;
  }
  if (method == "typeHierarchy/supertypes") {
    const text::JsonValue* params = field(message, "params");
    if (params == nullptr || !params->is_object()) {
      send_error(*id, INVALID_REQUEST, "supertypes needs params");
      return;
    }
    type_hierarchy_supertypes(*id, *params);
    return;
  }
  if (method == "typeHierarchy/subtypes") {
    const text::JsonValue* params = field(message, "params");
    if (params == nullptr || !params->is_object()) {
      send_error(*id, INVALID_REQUEST, "subtypes needs params");
      return;
    }
    type_hierarchy_subtypes(*id, *params);
    return;
  }
  if (method == "textDocument/codeLens") {
    const text::JsonValue* params = field(message, "params");
    if (params == nullptr || !params->is_object()) {
      send_error(*id, INVALID_REQUEST, "codeLens needs params");
      return;
    }
    code_lens(*id, *params);
    return;
  }
  if (method == "textDocument/prepareCallHierarchy") {
    const text::JsonValue* params = field(message, "params");
    if (params == nullptr || !params->is_object()) {
      send_error(*id, INVALID_REQUEST, "prepareCallHierarchy needs params");
      return;
    }
    call_hierarchy_prepare(*id, *params);
    return;
  }
  if (method == "callHierarchy/incomingCalls") {
    const text::JsonValue* params = field(message, "params");
    if (params == nullptr || !params->is_object()) {
      send_error(*id, INVALID_REQUEST, "incomingCalls needs params");
      return;
    }
    call_hierarchy_incoming(*id, *params);
    return;
  }
  if (method == "callHierarchy/outgoingCalls") {
    const text::JsonValue* params = field(message, "params");
    if (params == nullptr || !params->is_object()) {
      send_error(*id, INVALID_REQUEST, "outgoingCalls needs params");
      return;
    }
    call_hierarchy_outgoing(*id, *params);
    return;
  }
  if (method == "workspace/symbol") {
    const text::JsonValue* params = field(message, "params");
    if (params == nullptr || !params->is_object()) {
      send_error(*id, INVALID_REQUEST, "workspace/symbol needs params");
      return;
    }
    workspace_symbol(*id, *params);
    return;
  }
  if (method == "workspace/willRenameFiles") {
    const text::JsonValue* params = field(message, "params");
    if (params == nullptr || !params->is_object()) {
      send_error(*id, INVALID_REQUEST,
                 "workspace/willRenameFiles needs params");
      return;
    }
    will_rename_files(*id, *params);
    return;
  }
  if (method == "textDocument/linkedEditingRange") {
    const text::JsonValue* params = field(message, "params");
    if (params == nullptr || !params->is_object()) {
      send_error(*id, INVALID_REQUEST, "linkedEditingRange needs params");
      return;
    }
    linked_editing_range(*id, *params);
    return;
  }
  if (method == "textDocument/documentHighlight") {
    const text::JsonValue* params = field(message, "params");
    if (params == nullptr || !params->is_object()) {
      send_error(*id, INVALID_REQUEST, "documentHighlight needs params");
      return;
    }
    document_highlight(*id, *params);
    return;
  }
  if (method == "workspace/diagnostic") {
    workspace_diagnostic(*id);
    return;
  }
  if (method == "textDocument/diagnostic") {
    const text::JsonValue* params = field(message, "params");
    if (params == nullptr || !params->is_object()) {
      send_error(*id, INVALID_REQUEST, "diagnostic needs params");
      return;
    }
    diagnostic(*id, *params);
    return;
  }
  if (method == "textDocument/prepareRename") {
    const text::JsonValue* params = field(message, "params");
    if (params == nullptr || !params->is_object()) {
      send_error(*id, INVALID_REQUEST, "prepareRename needs params");
      return;
    }
    prepare_rename(*id, *params);
    return;
  }
  if (method == "textDocument/rename") {
    const text::JsonValue* params = field(message, "params");
    if (params == nullptr || !params->is_object()) {
      send_error(*id, INVALID_REQUEST, "rename needs params");
      return;
    }
    rename(*id, *params);
    return;
  }
  if (method == "textDocument/selectionRange") {
    const text::JsonValue* params = field(message, "params");
    if (params == nullptr || !params->is_object()) {
      send_error(*id, INVALID_REQUEST, "selectionRange needs params");
      return;
    }
    selection_range(*id, *params);
    return;
  }
  if (method == "textDocument/semanticTokens/range") {
    const text::JsonValue* params = field(message, "params");
    if (params == nullptr || !params->is_object()) {
      send_error(*id, INVALID_REQUEST, "semanticTokens/range needs params");
      return;
    }
    semantic_tokens_in_range(*id, *params);
    return;
  }
  if (method == "textDocument/semanticTokens/full/delta") {
    const text::JsonValue* params = field(message, "params");
    if (params == nullptr || !params->is_object()) {
      send_error(*id, INVALID_REQUEST, "semanticTokens delta needs params");
      return;
    }
    semantic_tokens_delta(*id, *params);
    return;
  }
  if (method == "textDocument/semanticTokens/full") {
    const text::JsonValue* params = field(message, "params");
    if (params == nullptr || !params->is_object()) {
      send_error(*id, INVALID_REQUEST, "semanticTokens needs params");
      return;
    }
    semantic_tokens_full(*id, *params);
    return;
  }
  if (method == "textDocument/codeAction") {
    const text::JsonValue* params = field(message, "params");
    if (params == nullptr || !params->is_object()) {
      send_error(*id, INVALID_REQUEST, "codeAction needs params");
      return;
    }
    code_action(*id, *params);
    return;
  }
  if (method == "textDocument/inlayHint") {
    const text::JsonValue* params = field(message, "params");
    if (params == nullptr || !params->is_object()) {
      send_error(*id, INVALID_REQUEST, "inlayHint needs params");
      return;
    }
    inlay_hint(*id, *params);
    return;
  }
  if (method == "textDocument/completion" ||
      method == "textDocument/signatureHelp") {
    const text::JsonValue* params = field(message, "params");
    if (params == nullptr || !params->is_object()) {
      send_error(*id, INVALID_REQUEST, "a completion query needs params");
      return;
    }
    if (method == "textDocument/completion") {
      completion(*id, *params);
    } else {
      signature(*id, *params);
    }
    return;
  }
  if (method == "textDocument/hover" || method == "alcy/layout") {
    const text::JsonValue* params = field(message, "params");
    if (params == nullptr || !params->is_object()) {
      send_error(*id, INVALID_REQUEST, "a layout query needs params");
      return;
    }
    if (method == "textDocument/hover") {
      hover(*id, *params);
    } else {
      layout(*id, *params);
    }
    return;
  }
  send_error(*id, METHOD_NOT_FOUND, "method not found");
}

void Server::handle_notification(const text::JsonValue& message) {
  const std::string_view method = string_field(message, "method");
  if (method == "exit") {
    exit_code_ = phase_ == Phase::ShuttingDown ? 0 : 1;
    phase_ = Phase::Exited;
    return;
  }
  if (method == "initialized") {
    if (phase_ == Phase::Starting) {
      phase_ = Phase::Running;
    }
    register_watchers();
    return;
  }
  if (phase_ != Phase::Running) {
    return;
  }
  const text::JsonValue* params = field(message, "params");
  if (params == nullptr || !params->is_object()) {
    return;
  }
  if (method == "textDocument/didOpen") {
    did_open(*params);
  } else if (method == "textDocument/didChange") {
    did_change(*params);
  } else if (method == "textDocument/didClose") {
    did_close(*params);
  } else if (method == "workspace/didChangeWatchedFiles") {
    watched_files_changed(*params);
  } else if (method == "workspace/didRenameFiles") {
    did_rename_files(*params);
  } else if (method == "$/cancelRequest") {
    if (const text::JsonValue* id = field(*params, "id"); id != nullptr) {
      std::string key = text::to_json(*id);
      // A cancel that arrives after its response cannot interrupt
      // anything; recording it would reject a later reuse of the id.
      if (!answered_.contains(key)) {
        cancelled_.insert(std::move(key));
      }
    }
    log_message(4, "cancellation requested");
  }
}

void Server::initialize(const text::JsonValue& id,
                        const text::JsonValue& message) {
  if (phase_ != Phase::Starting) {
    send_error(id, INVALID_REQUEST, "server is already initialized");
    return;
  }
  if (const text::JsonValue* params = field(message, "params");
      params != nullptr && params->is_object()) {
    encoding_ = negotiate_encoding(*params);
    cache_.set_encoding(encoding_);
    watched_files_supported_ = false;
    cache_.set_watched_files(false);
    if (const text::JsonValue* capabilities = params->find("capabilities");
        capabilities != nullptr && capabilities->is_object()) {
      if (const text::JsonValue* workspace = capabilities->find("workspace");
          workspace != nullptr && workspace->is_object()) {
        if (const text::JsonValue* watched =
                workspace->find("didChangeWatchedFiles");
            watched != nullptr && watched->is_object()) {
          if (const text::JsonValue* dynamic =
                  watched->find("dynamicRegistration");
              dynamic != nullptr && dynamic->is_bool()) {
            watched_files_supported_ = dynamic->as_bool();
            cache_.set_watched_files(watched_files_supported_);
          }
        }
      }
    }
  }
  text::JsonValue sync = text::JsonValue::make_object();
  sync.set("openClose", text::JsonValue::make_bool(true));
  // Full saves are not requested; the buffer the client holds is the
  // source of truth. Incremental changes keep a large file inexpensive.
  sync.set("change", text::JsonValue::make_number(2));
  sync.set("save", text::JsonValue::make_bool(false));

  text::JsonValue capabilities = text::JsonValue::make_object();
  capabilities.set("textDocumentSync", std::move(sync));
  // Position encoding defaults to UTF-16; advertising it keeps the
  // choice explicit for clients that read it.
  capabilities.set(
      "positionEncoding",
      make_string(encoding_ == PositionEncoding::Utf8 ? "utf-8" : "utf-16"));
  capabilities.set("documentFormattingProvider",
                   text::JsonValue::make_bool(true));
  capabilities.set("documentRangeFormattingProvider",
                   text::JsonValue::make_bool(true));
  capabilities.set("documentSymbolProvider", text::JsonValue::make_bool(true));
  capabilities.set("foldingRangeProvider", text::JsonValue::make_bool(true));
  capabilities.set("hoverProvider", text::JsonValue::make_bool(true));
  capabilities.set("definitionProvider", text::JsonValue::make_bool(true));
  capabilities.set("referencesProvider", text::JsonValue::make_bool(true));
  text::JsonValue completion_options = text::JsonValue::make_object();
  text::JsonValue completion_triggers = text::JsonValue::make_array();
  completion_triggers.push(make_string("."));
  completion_triggers.push(make_string(":"));
  completion_options.set("triggerCharacters", std::move(completion_triggers));
  capabilities.set("completionProvider", std::move(completion_options));
  text::JsonValue signature_options = text::JsonValue::make_object();
  text::JsonValue signature_triggers = text::JsonValue::make_array();
  signature_triggers.push(make_string("("));
  signature_triggers.push(make_string(","));
  signature_options.set("triggerCharacters", std::move(signature_triggers));
  capabilities.set("signatureHelpProvider", std::move(signature_options));
  capabilities.set("inlayHintProvider", text::JsonValue::make_bool(true));
  text::JsonValue action_kinds = text::JsonValue::make_array();
  for (const std::string_view kind :
       {CODE_ACTION_QUICKFIX, CODE_ACTION_REFACTOR, CODE_ACTION_SOURCE}) {
    action_kinds.push(text::JsonValue::make_string(std::string(kind)));
  }
  text::JsonValue action_provider = text::JsonValue::make_object();
  action_provider.set("codeActionKinds", std::move(action_kinds));
  capabilities.set("codeActionProvider", std::move(action_provider));
  text::JsonValue semantic = text::JsonValue::make_object();
  text::JsonValue legend = text::JsonValue::make_object();
  legend.set("tokenTypes", semantic_token_types());
  legend.set("tokenModifiers", semantic_token_modifier_names());
  semantic.set("legend", std::move(legend));
  text::JsonValue full = text::JsonValue::make_object();
  full.set("delta", text::JsonValue::make_bool(true));
  semantic.set("full", std::move(full));
  semantic.set("range", text::JsonValue::make_bool(true));
  capabilities.set("semanticTokensProvider", std::move(semantic));
  capabilities.set("documentHighlightProvider",
                   text::JsonValue::make_bool(true));
  capabilities.set("linkedEditingRangeProvider",
                   text::JsonValue::make_bool(true));
  capabilities.set("selectionRangeProvider", text::JsonValue::make_bool(true));
  text::JsonValue rename_provider = text::JsonValue::make_object();
  rename_provider.set("prepareProvider", text::JsonValue::make_bool(true));
  capabilities.set("renameProvider", std::move(rename_provider));
  capabilities.set("typeDefinitionProvider", text::JsonValue::make_bool(true));
  capabilities.set("implementationProvider", text::JsonValue::make_bool(true));
  capabilities.set("workspaceSymbolProvider", text::JsonValue::make_bool(true));
  capabilities.set("callHierarchyProvider", text::JsonValue::make_bool(true));
  capabilities.set("typeHierarchyProvider", text::JsonValue::make_bool(true));
  text::JsonValue code_lens = text::JsonValue::make_object();
  code_lens.set("resolveProvider", text::JsonValue::make_bool(false));
  capabilities.set("codeLensProvider", std::move(code_lens));
  text::JsonValue diagnostic_provider = text::JsonValue::make_object();
  diagnostic_provider.set("interFileDependencies",
                          text::JsonValue::make_bool(true));
  diagnostic_provider.set("workspaceDiagnostics",
                          text::JsonValue::make_bool(true));
  capabilities.set("diagnosticProvider", std::move(diagnostic_provider));
  text::JsonValue pattern = text::JsonValue::make_object();
  pattern.set("glob", make_string("**/*.al"));
  text::JsonValue rename_filter = text::JsonValue::make_object();
  rename_filter.set("scheme", make_string("file"));
  rename_filter.set("pattern", std::move(pattern));
  text::JsonValue rename_filters = text::JsonValue::make_array();
  rename_filters.push(std::move(rename_filter));
  text::JsonValue will_rename = text::JsonValue::make_object();
  will_rename.set("filters", std::move(rename_filters));
  text::JsonValue file_operations = text::JsonValue::make_object();
  file_operations.set("willRename", std::move(will_rename));
  text::JsonValue workspace_capability = text::JsonValue::make_object();
  workspace_capability.set("fileOperations", std::move(file_operations));
  capabilities.set("workspace", std::move(workspace_capability));
  text::JsonValue experimental = text::JsonValue::make_object();
  experimental.set("alcy/layout", text::JsonValue::make_bool(true));
  capabilities.set("experimental", std::move(experimental));

  text::JsonValue server_info = text::JsonValue::make_object();
  server_info.set("name", make_string("alcy-lsp"));
  server_info.set("version", make_string("0.1.0"));

  text::JsonValue result = text::JsonValue::make_object();
  result.set("capabilities", std::move(capabilities));
  result.set("serverInfo", std::move(server_info));

  phase_ = Phase::Running;
  log_message(3, "alcy-lsp 0.1.0 initialized");
  send_result(id, std::move(result));
}

void Server::shutdown(const text::JsonValue& id) {
  phase_ = Phase::ShuttingDown;
  send_result(id, text::JsonValue{});
}

const Document* Server::open_document_at(const text::JsonValue& params,
                                         Position* position) const {
  const text::JsonValue* text_document = field(params, "textDocument");
  const text::JsonValue* raw_position = field(params, "position");
  if (text_document == nullptr || !text_document->is_object() ||
      raw_position == nullptr || !raw_position->is_object()) {
    return nullptr;
  }
  *position = read_position(*raw_position);
  return documents_.find(string_field(*text_document, "uri"));
}

void Server::folding_range(const text::JsonValue& id,
                           const text::JsonValue& params) {
  const text::JsonValue* text_document = field(params, "textDocument");
  if (text_document == nullptr || !text_document->is_object()) {
    send_error(id, INVALID_REQUEST, "foldingRange needs a text document");
    return;
  }
  const Document* document =
      documents_.find(string_field(*text_document, "uri"));
  if (document == nullptr) {
    send_result(id, text::JsonValue::make_array());
    return;
  }
  send_result(id, document_folding_ranges(*document));
}

void Server::document_symbol(const text::JsonValue& id,
                             const text::JsonValue& params) {
  const text::JsonValue* text_document = field(params, "textDocument");
  if (text_document == nullptr || !text_document->is_object()) {
    send_error(id, INVALID_REQUEST, "documentSymbol needs a text document");
    return;
  }
  const Document* document =
      documents_.find(string_field(*text_document, "uri"));
  if (document == nullptr) {
    send_result(id, text::JsonValue::make_array());
    return;
  }
  send_result(id, document_symbols(*document, cache_.analysis_for(*document)));
}

void Server::hover(const text::JsonValue& id, const text::JsonValue& params) {
  Position position;
  const Document* document = open_document_at(params, &position);
  if (document == nullptr) {
    send_result(id, text::JsonValue{});
    return;
  }
  if (manifest_document(document->uri())) {
    const std::optional<std::string> markdown =
        manifest_hover(*document, position);
    if (!markdown.has_value()) {
      send_result(id, text::JsonValue{});
      return;
    }
    text::JsonValue contents = text::JsonValue::make_object();
    contents.set("kind", make_string("markdown"));
    contents.set("value", make_string(*markdown));
    text::JsonValue result = text::JsonValue::make_object();
    result.set("contents", std::move(contents));
    send_result(id, std::move(result));
    return;
  }
  if (in_attribute(document->text(),
                   document->index().byte_offset(document->text(), position))) {
    const std::optional<std::string> markdown = attribute_hover(
        *document, cache_.analysis_for(*document).context(), position);
    if (markdown.has_value()) {
      text::JsonValue contents = text::JsonValue::make_object();
      contents.set("kind", make_string("markdown"));
      contents.set("value", make_string(*markdown));
      text::JsonValue result = text::JsonValue::make_object();
      result.set("contents", std::move(contents));
      send_result(id, std::move(result));
      return;
    }
  }
  const DocumentAnalysis& analysis = cache_.analysis_for(*document);
  const std::optional<std::string> markdown =
      hover_markdown(*document, analysis, position);
  if (!markdown.has_value()) {
    send_result(id, text::JsonValue{});
    return;
  }
  text::JsonValue contents = text::JsonValue::make_object();
  contents.set("kind", make_string("markdown"));
  contents.set("value", make_string(*markdown));
  text::JsonValue result = text::JsonValue::make_object();
  result.set("contents", std::move(contents));
  send_result(id, std::move(result));
}

void Server::definition(const text::JsonValue& id,
                        const text::JsonValue& params) {
  Position position;
  const Document* document = open_document_at(params, &position);
  if (document == nullptr) {
    send_result(id, text::JsonValue{});
    return;
  }
  const DocumentAnalysis& analysis = cache_.analysis_for(*document);
  const std::optional<diag::Span> location =
      definition_at(*document, analysis, position);
  if (!location.has_value()) {
    send_result(id, text::JsonValue{});
    return;
  }
  const std::optional<SourceText> source =
      source_text_of(analysis, location->file);
  if (!source.has_value()) {
    send_result(id, text::JsonValue{});
    return;
  }
  send_result(id,
              location_json(source->uri, source->text, *location, encoding_));
}

void Server::type_definition(const text::JsonValue& id,
                             const text::JsonValue& params) {
  Position position;
  const Document* document = open_document_at(params, &position);
  if (document == nullptr) {
    send_result(id, text::JsonValue{});
    return;
  }
  const DocumentAnalysis& analysis = cache_.analysis_for(*document);
  const std::optional<diag::Span> location =
      type_definition_at(*document, analysis, position);
  if (!location.has_value()) {
    send_result(id, text::JsonValue{});
    return;
  }
  const std::optional<SourceText> source =
      source_text_of(analysis, location->file);
  if (!source.has_value()) {
    send_result(id, text::JsonValue{});
    return;
  }
  send_result(id,
              location_json(source->uri, source->text, *location, encoding_));
}

void Server::code_lens(const text::JsonValue& id,
                       const text::JsonValue& params) {
  const text::JsonValue* text_document = field(params, "textDocument");
  if (text_document == nullptr || !text_document->is_object()) {
    send_result(id, text::JsonValue::make_array());
    return;
  }
  const Document* document =
      documents_.find(string_field(*text_document, "uri"));
  if (document == nullptr) {
    send_result(id, text::JsonValue::make_array());
    return;
  }
  send_result(id, code_lenses(*document, cache_.analysis_for(*document)));
}

void Server::type_hierarchy_prepare(const text::JsonValue& id,
                                    const text::JsonValue& params) {
  Position position;
  const Document* document = open_document_at(params, &position);
  if (document == nullptr) {
    send_result(id, text::JsonValue::make_array());
    return;
  }
  send_result(id, prepare_type_hierarchy(
                      *document, cache_.analysis_for(*document), position));
}

void Server::type_hierarchy_supertypes(const text::JsonValue& id,
                                       const text::JsonValue& params) {
  const text::JsonValue* item = field(params, "item");
  const text::JsonValue* uri =
      item != nullptr && item->is_object() ? field(*item, "uri") : nullptr;
  if (uri == nullptr || !uri->is_string()) {
    send_result(id, text::JsonValue::make_array());
    return;
  }
  const Document* document = documents_.find(uri->as_string());
  if (document == nullptr) {
    send_result(id, text::JsonValue::make_array());
    return;
  }
  send_result(id, supertypes(*document, cache_.analysis_for(*document), *item));
}

void Server::type_hierarchy_subtypes(const text::JsonValue& id,
                                     const text::JsonValue& params) {
  const text::JsonValue* item = field(params, "item");
  const text::JsonValue* uri =
      item != nullptr && item->is_object() ? field(*item, "uri") : nullptr;
  if (uri == nullptr || !uri->is_string()) {
    send_result(id, text::JsonValue::make_array());
    return;
  }
  const Document* document = documents_.find(uri->as_string());
  if (document == nullptr) {
    send_result(id, text::JsonValue::make_array());
    return;
  }
  send_result(id, subtypes(*document, cache_.analysis_for(*document), *item));
}

void Server::call_hierarchy_prepare(const text::JsonValue& id,
                                    const text::JsonValue& params) {
  Position position;
  const Document* document = open_document_at(params, &position);
  if (document == nullptr) {
    send_result(id, text::JsonValue::make_array());
    return;
  }
  send_result(id, prepare_call_hierarchy(
                      *document, cache_.analysis_for(*document), position));
}

void Server::call_hierarchy_incoming(const text::JsonValue& id,
                                     const text::JsonValue& params) {
  const text::JsonValue* item = field(params, "item");
  const text::JsonValue* uri =
      item != nullptr && item->is_object() ? field(*item, "uri") : nullptr;
  if (uri == nullptr || !uri->is_string()) {
    send_result(id, text::JsonValue::make_array());
    return;
  }
  const Document* document = nullptr;
  const DocumentAnalysis* analysis = nullptr;
  source::FileId item_file = source::UNKNOWN_FILE;
  for (const auto& [candidate_uri, candidate] : documents_.documents()) {
    (void)candidate_uri;
    const DocumentAnalysis& found = cache_.analysis_for(candidate);
    if (!found.ok()) {
      continue;
    }
    const std::optional<source::FileId> file =
        file_of_uri(found, uri->as_string());
    if (!file.has_value()) {
      continue;
    }
    document = &candidate;
    analysis = &found;
    item_file = *file;
    break;
  }
  if (analysis == nullptr) {
    send_result(id, text::JsonValue::make_array());
    return;
  }
  send_result(id, incoming_calls(*document, *analysis, *item, item_file));
}

void Server::call_hierarchy_outgoing(const text::JsonValue& id,
                                     const text::JsonValue& params) {
  const text::JsonValue* item = field(params, "item");
  const text::JsonValue* uri =
      item != nullptr && item->is_object() ? field(*item, "uri") : nullptr;
  if (uri == nullptr || !uri->is_string()) {
    send_result(id, text::JsonValue::make_array());
    return;
  }
  const Document* document = nullptr;
  const DocumentAnalysis* analysis = nullptr;
  source::FileId item_file = source::UNKNOWN_FILE;
  for (const auto& [candidate_uri, candidate] : documents_.documents()) {
    (void)candidate_uri;
    const DocumentAnalysis& found = cache_.analysis_for(candidate);
    if (!found.ok()) {
      continue;
    }
    const std::optional<source::FileId> file =
        file_of_uri(found, uri->as_string());
    if (!file.has_value()) {
      continue;
    }
    document = &candidate;
    analysis = &found;
    item_file = *file;
    break;
  }
  if (analysis == nullptr) {
    send_result(id, text::JsonValue::make_array());
    return;
  }
  send_result(id, outgoing_calls(*document, *analysis, *item, item_file));
}

void Server::workspace_symbol(const text::JsonValue& id,
                              const text::JsonValue& params) {
  send_result(
      id, workspace_symbols(documents_, cache_, string_field(params, "query")));
}

void Server::will_rename_files(const text::JsonValue& id,
                               const text::JsonValue& params) {
  std::optional<text::JsonValue> edit =
      lsp::will_rename_files(documents_, cache_, params);
  if (!edit.has_value()) {
    send_result(id, text::JsonValue{});
    return;
  }
  send_result(id, std::move(*edit));
}

void Server::implementation(const text::JsonValue& id,
                            const text::JsonValue& params) {
  Position position;
  const Document* document = open_document_at(params, &position);
  if (document == nullptr) {
    send_result(id, text::JsonValue::make_array());
    return;
  }
  const DocumentAnalysis& analysis = cache_.analysis_for(*document);
  const std::vector<diag::Span> locations =
      implementation_at(*document, analysis, position);
  text::JsonValue result = text::JsonValue::make_array();
  PositionCache positions;
  for (const diag::Span span : locations) {
    auto location =
        location_json(analysis, span.file, span, encoding_, &positions);
    if (location.has_value()) {
      result.push(std::move(*location));
    }
  }
  send_result(id, std::move(result));
}

void Server::references(const text::JsonValue& id,
                        const text::JsonValue& params) {
  Position position;
  const Document* document = open_document_at(params, &position);
  if (document == nullptr) {
    send_result(id, text::JsonValue::make_array());
    return;
  }
  bool include_declaration = true;
  if (const text::JsonValue* context = field(params, "context");
      context != nullptr && context->is_object()) {
    if (const text::JsonValue* include = context->find("includeDeclaration");
        include != nullptr && include->is_bool()) {
      include_declaration = include->as_bool();
    }
  }
  const DocumentAnalysis& analysis = cache_.analysis_for(*document);
  text::JsonValue result = text::JsonValue::make_array();
  PositionCache positions;
  const auto push = [&](diag::Span span) {
    const std::optional<std::string> uri = uri_of_file(analysis, span.file);
    if (!uri.has_value()) {
      return;
    }
    const std::optional<std::string_view> text =
        analysis.context().sources.bytes(span.file);
    if (!text.has_value()) {
      return;
    }
    result.push(location_json(*uri, *text, span, encoding_, &positions));
  };
  if (include_declaration) {
    if (const std::optional<diag::Span> location =
            definition_at(*document, analysis, position)) {
      push(*location);
    }
  }
  for (const ReferenceSite site :
       references_at(*document, analysis, position)) {
    push(site.span);
  }
  send_result(id, std::move(result));
}

void Server::completion(const text::JsonValue& id,
                        const text::JsonValue& params) {
  Position position;
  const Document* document = open_document_at(params, &position);
  if (document == nullptr) {
    send_result(id, text::JsonValue::make_array());
    return;
  }
  if (manifest_document(document->uri())) {
    send_result(id, manifest_completion(*document, position));
    return;
  }
  if (in_attribute(document->text(),
                   document->index().byte_offset(document->text(), position))) {
    send_result(id, attribute_completion(*document, position));
    return;
  }
  send_result(id, completion_items(*document, cache_.analysis_for(*document),
                                   position));
}

void Server::signature(const text::JsonValue& id,
                       const text::JsonValue& params) {
  Position position;
  const Document* document = open_document_at(params, &position);
  if (document == nullptr) {
    send_result(id, text::JsonValue{});
    return;
  }
  send_result(
      id, signature_help(*document, cache_.analysis_for(*document), position));
}

void Server::inlay_hint(const text::JsonValue& id,
                        const text::JsonValue& params) {
  const text::JsonValue* text_document = field(params, "textDocument");
  if (text_document == nullptr || !text_document->is_object()) {
    send_result(id, text::JsonValue::make_array());
    return;
  }
  const Document* document =
      documents_.find(string_field(*text_document, "uri"));
  if (document == nullptr) {
    send_result(id, text::JsonValue::make_array());
    return;
  }
  send_result(id, inlay_hints(*document, cache_.analysis_for(*document)));
}

void Server::code_action(const text::JsonValue& id,
                         const text::JsonValue& params) {
  const text::JsonValue* text_document = field(params, "textDocument");
  if (text_document == nullptr || !text_document->is_object()) {
    send_result(id, text::JsonValue::make_array());
    return;
  }
  const Document* document =
      documents_.find(string_field(*text_document, "uri"));
  const text::JsonValue* range = field(params, "range");
  if (document == nullptr || range == nullptr || !range->is_object()) {
    send_result(id, text::JsonValue::make_array());
    return;
  }
  const text::JsonValue* start = range->find("start");
  const text::JsonValue* end = range->find("end");
  if (start == nullptr || end == nullptr) {
    send_result(id, text::JsonValue::make_array());
    return;
  }
  text::JsonValue actions = code_actions(
      *document, cache_, read_position(*start), read_position(*end));
  const text::JsonValue* context = field(params, "context");
  const text::JsonValue* only =
      context == nullptr ? nullptr : field(*context, "only");
  if (only != nullptr && only->is_array()) {
    text::JsonValue filtered = text::JsonValue::make_array();
    if (!only->as_array().empty()) {
      for (const text::JsonValue& action : actions.as_array()) {
        const text::JsonValue* kind = action.find("kind");
        if (kind == nullptr || !kind->is_string()) {
          continue;
        }
        for (const text::JsonValue& wanted : only->as_array()) {
          if (!wanted.is_string()) {
            continue;
          }
          const std::string_view requested = wanted.as_string();
          const std::string_view offered = kind->as_string();
          // CodeActionKind matches on a dot boundary: "quickfix" is
          // not a prefix of another kind in the same family.
          if (offered == requested || (offered.starts_with(requested) &&
                                       offered.size() > requested.size() &&
                                       offered[requested.size()] == '.')) {
            filtered.push(action);
            break;
          }
        }
      }
    }
    actions = std::move(filtered);
  }
  send_result(id, std::move(actions));
}

void Server::linked_editing_range(const text::JsonValue& id,
                                  const text::JsonValue& params) {
  Position position;
  const Document* document = open_document_at(params, &position);
  if (document == nullptr) {
    send_result(id, text::JsonValue{});
    return;
  }
  send_result(id, linked_editing_ranges(
                      *document, cache_.analysis_for(*document), position));
}

void Server::document_highlight(const text::JsonValue& id,
                                const text::JsonValue& params) {
  Position position;
  const Document* document = open_document_at(params, &position);
  if (document == nullptr) {
    send_result(id, text::JsonValue::make_array());
    return;
  }
  send_result(id, document_highlights(*document, cache_.analysis_for(*document),
                                      position));
}

void Server::diagnostic(const text::JsonValue& id,
                        const text::JsonValue& params) {
  const text::JsonValue* text_document = field(params, "textDocument");
  if (text_document == nullptr || !text_document->is_object()) {
    send_result(id, text::JsonValue{});
    return;
  }
  const Document* document =
      documents_.find(string_field(*text_document, "uri"));
  if (document == nullptr) {
    send_result(id, text::JsonValue{});
    return;
  }
  if (!cache_.analysis_for(*document).ok()) {
    log_message(2, "the package could not be analyzed");
  }
  send_result(id, diagnostics_.pull(*document, cache_,
                                    string_field(params, "previousResultId")));
}

void Server::workspace_diagnostic(const text::JsonValue& id) {
  send_result(id, workspace_diagnostic_report(documents_, cache_));
}

void Server::prepare_rename(const text::JsonValue& id,
                            const text::JsonValue& params) {
  Position position;
  const Document* document = open_document_at(params, &position);
  if (document == nullptr) {
    send_result(id, text::JsonValue{});
    return;
  }
  const std::optional<RenameTarget> target =
      rename_target(*document, cache_.analysis_for(*document), position);
  if (!target.has_value()) {
    send_result(id, text::JsonValue{});
    return;
  }
  text::JsonValue result = text::JsonValue::make_object();
  result.set("range",
             range_json(*document, target->span.offset, target->span.length));
  result.set("placeholder", text::JsonValue::make_string(target->name));
  send_result(id, std::move(result));
}

void Server::rename(const text::JsonValue& id, const text::JsonValue& params) {
  Position position;
  const Document* document = open_document_at(params, &position);
  const text::JsonValue* new_name = field(params, "newName");
  if (new_name == nullptr || !new_name->is_string() ||
      !is_rename_identifier(new_name->as_string())) {
    send_error(id, INVALID_PARAMS, "newName is not an identifier");
    return;
  }
  if (document == nullptr) {
    send_result(id, text::JsonValue{});
    return;
  }
  const std::optional<text::JsonValue> edit =
      workspace_rename(*document, cache_.analysis_for(*document), position,
                       new_name->as_string());
  if (!edit.has_value()) {
    send_result(id, text::JsonValue{});
    return;
  }
  send_result(id, *edit);
}

void Server::selection_range(const text::JsonValue& id,
                             const text::JsonValue& params) {
  const text::JsonValue* text_document = field(params, "textDocument");
  const text::JsonValue* list = field(params, "positions");
  if (text_document == nullptr || list == nullptr || !list->is_array()) {
    send_result(id, text::JsonValue::make_array());
    return;
  }
  const Document* document =
      documents_.find(string_field(*text_document, "uri"));
  if (document == nullptr) {
    send_result(id, text::JsonValue::make_array());
    return;
  }
  std::vector<Position> positions;
  for (const text::JsonValue& item : list->as_array()) {
    if (item.is_object()) {
      positions.push_back(read_position(item));
    }
  }
  send_result(id, selection_ranges(*document, cache_.analysis_for(*document),
                                   positions));
}

void Server::semantic_tokens_full(const text::JsonValue& id,
                                  const text::JsonValue& params) {
  const text::JsonValue* text_document = field(params, "textDocument");
  if (text_document == nullptr || !text_document->is_object()) {
    send_result(id, semantic_tokens_empty());
    return;
  }
  const Document* document =
      documents_.find(string_field(*text_document, "uri"));
  if (document == nullptr) {
    send_result(id, semantic_tokens_empty());
    return;
  }
  send_result(id, tokens_.full(*document, cache_.analysis_for(*document)));
}

void Server::semantic_tokens_delta(const text::JsonValue& id,
                                   const text::JsonValue& params) {
  const text::JsonValue* text_document = field(params, "textDocument");
  if (text_document == nullptr || !text_document->is_object()) {
    send_result(id, semantic_tokens_empty());
    return;
  }
  const Document* document =
      documents_.find(string_field(*text_document, "uri"));
  if (document == nullptr) {
    send_result(id, semantic_tokens_empty());
    return;
  }
  const std::string_view previous = string_field(params, "previousResultId");
  send_result(
      id, tokens_.delta(*document, cache_.analysis_for(*document), previous));
}

void Server::semantic_tokens_in_range(const text::JsonValue& id,
                                      const text::JsonValue& params) {
  const text::JsonValue* text_document = field(params, "textDocument");
  const text::JsonValue* range = field(params, "range");
  if (text_document == nullptr || !text_document->is_object() ||
      range == nullptr || !range->is_object()) {
    send_result(id, semantic_tokens_empty());
    return;
  }
  const Document* document =
      documents_.find(string_field(*text_document, "uri"));
  const text::JsonValue* start = field(*range, "start");
  const text::JsonValue* end = field(*range, "end");
  if (document == nullptr || start == nullptr || end == nullptr) {
    send_result(id, semantic_tokens_empty());
    return;
  }
  send_result(id, tokens_.range(*document, cache_.analysis_for(*document),
                                read_position(*start), read_position(*end)));
}

void Server::layout(const text::JsonValue& id, const text::JsonValue& params) {
  Position position;
  const Document* document = open_document_at(params, &position);
  if (document == nullptr) {
    send_result(id, text::JsonValue{});
    return;
  }
  const DocumentAnalysis& analysis = cache_.analysis_for(*document);
  text::JsonValue result = text::JsonValue::make_object();
  if (const std::optional<StructLayout> layout =
          struct_layout_at(*document, analysis, position);
      layout.has_value()) {
    result.set("kind", make_string("struct"));
    result.set("layout", struct_layout_json(*layout));
    send_result(id, std::move(result));
    return;
  }
  if (const std::optional<EnumLayout> layout =
          enum_layout_at(*document, analysis, position);
      layout.has_value()) {
    result.set("kind", make_string("enum"));
    result.set("layout", enum_layout_json(*layout));
    send_result(id, std::move(result));
    return;
  }
  send_result(id, text::JsonValue{});
}

void Server::did_open(const text::JsonValue& params) {
  const text::JsonValue* text_document = field(params, "textDocument");
  if (text_document == nullptr || !text_document->is_object()) {
    return;
  }
  Document& document =
      documents_.open(std::string(string_field(*text_document, "uri")),
                      std::string(string_field(*text_document, "languageId")),
                      int_field(*text_document, "version", 0),
                      std::string(string_field(*text_document, "text")));
  document.set_encoding(encoding_);
  cache_.invalidate_all();
  // Opening a file can change what a sibling's names resolve to.
  tokens_.clear();
  publish_diagnostics(document);
}

void Server::did_change(const text::JsonValue& params) {
  const text::JsonValue* text_document = field(params, "textDocument");
  if (text_document == nullptr || !text_document->is_object()) {
    return;
  }
  const std::string_view uri = string_field(*text_document, "uri");
  Document* document = documents_.find(uri);
  if (document == nullptr) {
    return;
  }
  std::vector<ContentChange> changes;
  const text::JsonValue* list = field(params, "contentChanges");
  if (list != nullptr && list->is_array()) {
    for (const text::JsonValue& item : list->as_array()) {
      if (item.is_object()) {
        changes.push_back(read_change(item));
      }
    }
  }
  document->apply(
      changes, int_field(*text_document, "version", document->version() + 1));
  cache_.invalidate(*document);
  for (const auto& [other_uri, other] : documents_.documents()) {
    if (cache_.same_package(*document, other)) {
      // A sibling edit can change this buffer's resolved token kinds
      // even though its own version did not move.
      tokens_.erase(other_uri);
      publish_diagnostics(other);
    }
  }
}

void Server::did_close(const text::JsonValue& params) {
  const text::JsonValue* text_document = field(params, "textDocument");
  if (text_document == nullptr || !text_document->is_object()) {
    return;
  }
  const std::string_view uri = string_field(*text_document, "uri");
  documents_.close(uri);
  cache_.invalidate_all();
  cache_.erase(uri);
  // Closing a file can undo a sibling's resolved declarations.
  tokens_.clear();
  diagnostics_.erase(uri);
  publish_empty_diagnostics(uri);
}

void Server::formatting(const text::JsonValue& id,
                        const text::JsonValue& params) {
  const text::JsonValue* text_document = field(params, "textDocument");
  if (text_document == nullptr || !text_document->is_object()) {
    send_error(id, INVALID_REQUEST, "formatting needs a text document");
    return;
  }
  const Document* document =
      documents_.find(string_field(*text_document, "uri"));
  if (document == nullptr) {
    send_error(id, INVALID_REQUEST, "document is not open");
    return;
  }
  send_result(id, document_formatting(*document));
}

void Server::range_formatting(const text::JsonValue& id,
                              const text::JsonValue& params) {
  const text::JsonValue* text_document = field(params, "textDocument");
  const text::JsonValue* range = field(params, "range");
  if (text_document == nullptr || !text_document->is_object() ||
      range == nullptr || !range->is_object()) {
    send_error(id, INVALID_REQUEST, "range formatting needs a range");
    return;
  }
  const Document* document =
      documents_.find(string_field(*text_document, "uri"));
  const text::JsonValue* start = range->find("start");
  const text::JsonValue* end = range->find("end");
  if (document == nullptr) {
    send_error(id, INVALID_REQUEST, "document is not open");
    return;
  }
  if (start == nullptr || end == nullptr) {
    send_error(id, INVALID_REQUEST, "range formatting needs both ends");
    return;
  }
  send_result(id, document_range_formatting(*document, read_position(*start),
                                            read_position(*end)));
}

void Server::register_watchers() {
  if (!watched_files_supported_) {
    return;
  }
  text::JsonValue watchers = text::JsonValue::make_array();
  for (const char* pattern : {"**/*.al", "**/alcy.toml", "**/lint.toml"}) {
    text::JsonValue watcher = text::JsonValue::make_object();
    watcher.set("globPattern", make_string(pattern));
    watchers.push(std::move(watcher));
  }
  text::JsonValue options = text::JsonValue::make_object();
  options.set("watchers", std::move(watchers));
  text::JsonValue registration = text::JsonValue::make_object();
  registration.set("id", make_string("alcy-watched-files"));
  registration.set("method", make_string("workspace/didChangeWatchedFiles"));
  registration.set("registerOptions", std::move(options));
  text::JsonValue registrations = text::JsonValue::make_array();
  registrations.push(std::move(registration));
  text::JsonValue params = text::JsonValue::make_object();
  params.set("registrations", std::move(registrations));
  send_request("alcy-register-watchers", "client/registerCapability",
               std::move(params));
}

void Server::watched_files_changed(const text::JsonValue& params) {
  (void)params;
  watched_files_pending_ = true;
}

void Server::did_rename_files(const text::JsonValue& params) {
  (void)params;
  log_message(4, "files renamed; refreshing package analyses");
  cache_.clear();
  // Kinds resolved by the old analysis must not be served under a new
  // version that kept the same result id.
  tokens_.clear();
  for (const auto& [uri, document] : documents_.documents()) {
    (void)uri;
    publish_diagnostics(document);
  }
}

void Server::flush_watched_files() {
  watched_files_pending_ = false;
  log_message(4, "watched files changed; refreshing package analyses");
  cache_.clear();
  // The token array holds kinds resolved by the old analysis. Reuse of
  // a version that did not change must not hide a disk edit.
  tokens_.clear();
  for (const auto& [uri, document] : documents_.documents()) {
    (void)uri;
    publish_diagnostics(document);
  }
}

void Server::publish_diagnostics(const Document& document) {
  text::JsonValue params = text::JsonValue::make_object();
  params.set("uri", make_string(document.uri()));
  params.set("diagnostics", manifest_document(document.uri())
                                ? manifest_diagnostics(document, documents_)
                                : document_diagnostics(document, cache_));
  send_notification("textDocument/publishDiagnostics", std::move(params));
}

void Server::publish_empty_diagnostics(std::string_view uri) {
  text::JsonValue params = text::JsonValue::make_object();
  params.set("uri", make_string(uri));
  params.set("diagnostics", text::JsonValue::make_array());
  send_notification("textDocument/publishDiagnostics", std::move(params));
}

void Server::note_answered(const text::JsonValue& id) {
  if (id.is_null()) {
    return;
  }
  answered_.insert(text::to_json(id));
  cancelled_.erase(text::to_json(id));
}

void Server::send_result(const text::JsonValue& id, text::JsonValue result) {
  note_answered(id);
  text::JsonValue message = text::JsonValue::make_object();
  message.set("jsonrpc", make_string("2.0"));
  message.set("id", id);
  message.set("result", std::move(result));
  transport_.write_message(text::to_json(message));
}

void Server::send_error(const text::JsonValue& id,
                        i32 code,
                        std::string_view message_text) {
  note_answered(id);
  text::JsonValue error = text::JsonValue::make_object();
  error.set("code", text::JsonValue::make_number(static_cast<f64>(code)));
  error.set("message", make_string(message_text));

  text::JsonValue message = text::JsonValue::make_object();
  message.set("jsonrpc", make_string("2.0"));
  message.set("id", id);
  message.set("error", std::move(error));
  transport_.write_message(text::to_json(message));
}

void Server::log_message(i32 type, std::string_view message) {
  text::JsonValue params = text::JsonValue::make_object();
  params.set("type", text::JsonValue::make_number(static_cast<f64>(type)));
  params.set("message", text::JsonValue::make_string(std::string(message)));
  send_notification("window/logMessage", std::move(params));
}

void Server::send_request(std::string_view id,
                          std::string_view method,
                          text::JsonValue params) {
  text::JsonValue message = text::JsonValue::make_object();
  message.set("jsonrpc", make_string("2.0"));
  message.set("id", make_string(id));
  message.set("method", make_string(method));
  message.set("params", std::move(params));
  transport_.write_message(text::to_json(message));
}

void Server::send_notification(std::string_view method,
                               text::JsonValue params) {
  text::JsonValue message = text::JsonValue::make_object();
  message.set("jsonrpc", make_string("2.0"));
  message.set("method", make_string(method));
  message.set("params", std::move(params));
  transport_.write_message(text::to_json(message));
}

}  // namespace lsp
