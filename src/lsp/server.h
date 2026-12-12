// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <deque>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>

#include "fpag/base/numeric.h"
#include "lsp/analysis_cache.h"
#include "lsp/diagnostics.h"
#include "lsp/document.h"
#include "lsp/semantic_tokens.h"
#include "lsp/transport.h"
#include "text/json.h"

namespace lsp {

constexpr usize MAX_PENDING_CANCELLATIONS = 1024;

// A bounded set of pending cancellation ids with FIFO eviction.
class BoundedIdSet {
 public:
  explicit BoundedIdSet(usize limit) : limit_(limit) {}

  bool contains(std::string_view id) const {
    return ids_.contains(std::string(id));
  }

  void insert(std::string id) {
    if (ids_.contains(id)) {
      return;
    }
    if (order_.size() >= limit_) {
      ids_.erase(order_.front());
      order_.pop_front();
    }
    order_.push_back(id);
    ids_.insert(std::move(id));
  }

  void erase(std::string_view id) {
    const auto found = ids_.find(std::string(id));
    if (found == ids_.end()) {
      return;
    }
    ids_.erase(found);
    for (auto it = order_.begin(); it != order_.end(); ++it) {
      if (*it == id) {
        order_.erase(it);
        return;
      }
    }
  }

 private:
  usize limit_;
  std::unordered_set<std::string> ids_;
  std::deque<std::string> order_;
};

// The LSP message loop: reads frames, routes each JSON-RPC request or
// notification, and writes the responses and diagnostics. One instance
// serves one client over one transport.
class Server {
 public:
  explicit Server(Transport& transport)
      : transport_(transport), cache_(documents_) {}

  // Runs until the client sends `exit` or closes the input, and returns
  // the process exit code the protocol asks for.
  i32 run();

 private:
  void handle(std::string_view payload);
  void handle_request(const text::JsonValue& message);
  void handle_notification(const text::JsonValue& message);
  void initialize(const text::JsonValue& id, const text::JsonValue& message);
  void shutdown(const text::JsonValue& id);
  void did_open(const text::JsonValue& params);
  void did_change(const text::JsonValue& params);
  void did_close(const text::JsonValue& params);
  void register_watchers();
  void watched_files_changed(const text::JsonValue& params);
  void did_rename_files(const text::JsonValue& params);
  void formatting(const text::JsonValue& id, const text::JsonValue& params);
  void range_formatting(const text::JsonValue& id,
                        const text::JsonValue& params);
  void folding_range(const text::JsonValue& id, const text::JsonValue& params);
  void document_symbol(const text::JsonValue& id,
                       const text::JsonValue& params);
  void hover(const text::JsonValue& id, const text::JsonValue& params);
  void definition(const text::JsonValue& id, const text::JsonValue& params);
  void references(const text::JsonValue& id, const text::JsonValue& params);
  void completion(const text::JsonValue& id, const text::JsonValue& params);
  void signature(const text::JsonValue& id, const text::JsonValue& params);
  void semantic_tokens_full(const text::JsonValue& id,
                            const text::JsonValue& params);
  void semantic_tokens_in_range(const text::JsonValue& id,
                                const text::JsonValue& params);
  void semantic_tokens_delta(const text::JsonValue& id,
                             const text::JsonValue& params);
  void selection_range(const text::JsonValue& id,
                       const text::JsonValue& params);
  void prepare_rename(const text::JsonValue& id, const text::JsonValue& params);
  void rename(const text::JsonValue& id, const text::JsonValue& params);
  void type_definition(const text::JsonValue& id,
                       const text::JsonValue& params);
  void implementation(const text::JsonValue& id, const text::JsonValue& params);
  void workspace_symbol(const text::JsonValue& id,
                        const text::JsonValue& params);
  void will_rename_files(const text::JsonValue& id,
                         const text::JsonValue& params);
  void code_lens(const text::JsonValue& id, const text::JsonValue& params);
  void type_hierarchy_prepare(const text::JsonValue& id,
                              const text::JsonValue& params);
  void type_hierarchy_supertypes(const text::JsonValue& id,
                                 const text::JsonValue& params);
  void type_hierarchy_subtypes(const text::JsonValue& id,
                               const text::JsonValue& params);
  void call_hierarchy_prepare(const text::JsonValue& id,
                              const text::JsonValue& params);
  void call_hierarchy_incoming(const text::JsonValue& id,
                               const text::JsonValue& params);
  void call_hierarchy_outgoing(const text::JsonValue& id,
                               const text::JsonValue& params);
  void inlay_hint(const text::JsonValue& id, const text::JsonValue& params);
  void code_action(const text::JsonValue& id, const text::JsonValue& params);
  void document_highlight(const text::JsonValue& id,
                          const text::JsonValue& params);
  void linked_editing_range(const text::JsonValue& id,
                            const text::JsonValue& params);
  void diagnostic(const text::JsonValue& id, const text::JsonValue& params);
  void workspace_diagnostic(const text::JsonValue& id);
  void layout(const text::JsonValue& id, const text::JsonValue& params);
  // The open document a request names, with its position read out.
  const Document* open_document_at(const text::JsonValue& params,
                                   Position* position) const;
  void publish_diagnostics(const Document& document);
  void publish_empty_diagnostics(std::string_view uri);
  void send_result(const text::JsonValue& id, text::JsonValue result);
  void send_error(const text::JsonValue& id,
                  i32 code,
                  std::string_view message);
  void send_notification(std::string_view method, text::JsonValue params);
  void log_message(i32 type, std::string_view message);
  void flush_watched_files();
  void note_answered(const text::JsonValue& id);
  void send_request(std::string_view id,
                    std::string_view method,
                    text::JsonValue params);

  Transport& transport_;
  DocumentStore documents_;
  AnalysisCache cache_;
  SemanticTokensCache tokens_;
  DiagnosticsCache diagnostics_;
  PositionEncoding encoding_ = PositionEncoding::Utf16;
  bool watched_files_supported_ = false;
  bool watched_files_pending_ = false;
  BoundedIdSet cancelled_{MAX_PENDING_CANCELLATIONS};
  // Ids whose response has already gone out. This set is intentionally
  // unbounded: evicting an id would make a late cancel for it look like
  // a pending one and reject a later reuse. Ids are short and a session
  // answers a bounded number of requests, so keeping them is cheaper
  // than answering a live request with a cancellation error.
  std::unordered_set<std::string> answered_;
  // Where the session stands in the protocol's lifecycle: nothing
  // is answered before initialize, everything is after it, and the
  // shutdown answer closes requests without closing the session.
  enum class Phase : u8 { Starting, Running, ShuttingDown, Exited };
  Phase phase_ = Phase::Starting;
  i32 exit_code_ = 0;
};

}  // namespace lsp
