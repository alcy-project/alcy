// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <initializer_list>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diag/diagnostic.h"
#include "diag/origin.h"
#include "diag/span.h"
#include "fmt/format.h"
#include "fpag/base/numeric.h"
#include "i18n/language.h"
#include "i18n/messages.h"

namespace diag {

class DiagBag;

class DiagnosticBuilder {
 public:
  DiagnosticBuilder(const DiagnosticBuilder&) = delete;
  DiagnosticBuilder& operator=(const DiagnosticBuilder&) = delete;
  DiagnosticBuilder(DiagnosticBuilder&&) noexcept;
  DiagnosticBuilder& operator=(DiagnosticBuilder&&) noexcept;
  ~DiagnosticBuilder() = default;

  DiagnosticBuilder& primary(Origin origin, std::string_view message = {});
  DiagnosticBuilder& primary(Span span, std::string_view message = {});
  DiagnosticBuilder& related(Origin origin,
                             std::string_view message,
                             AnnotationRole role = AnnotationRole::Context);
  DiagnosticBuilder& related(Span span,
                             std::string_view message,
                             AnnotationRole role = AnnotationRole::Context);
  DiagnosticBuilder& note(std::string_view message);
  DiagnosticBuilder& help(std::string_view message);
  DiagnosticBuilder& suggestion(Suggestion suggestion,
                                std::span<const TextEdit> edits);
  DiagnosticBuilder& suggestion(Suggestion suggestion,
                                std::initializer_list<TextEdit> edits) {
    return this->suggestion(suggestion, std::span<const TextEdit>(edits));
  }
  DiagnosticBuilder& details(Hint hint);

  template <i18n::Key K, typename... Args>
  DiagnosticBuilder& primary(Origin origin, Args&&... args) {
    return primary(origin, compose<K>(std::forward<Args>(args)...));
  }

  template <i18n::Key K, typename... Args>
  DiagnosticBuilder& related(Origin origin, Args&&... args) {
    return related(origin, compose<K>(std::forward<Args>(args)...),
                   AnnotationRole::Context);
  }

  template <i18n::Key K, typename... Args>
  DiagnosticBuilder& evaluation(Origin origin, Args&&... args) {
    return related(origin, compose<K>(std::forward<Args>(args)...),
                   AnnotationRole::Evaluation);
  }

  template <i18n::Key K, typename... Args>
  DiagnosticBuilder& note(Args&&... args) {
    return note(compose<K>(std::forward<Args>(args)...));
  }

  template <i18n::Key K, typename... Args>
  DiagnosticBuilder& help(Args&&... args) {
    return help(compose<K>(std::forward<Args>(args)...));
  }

  template <i18n::Key K, typename... Args>
  DiagnosticBuilder& suggestion(FixKind kind,
                                Applicability applicability,
                                std::span<const TextEdit> edits,
                                Args&&... args) {
    return suggestion(
        Suggestion{.message = compose<K>(std::forward<Args>(args)...),
                   .kind = kind,
                   .applicability = applicability},
        edits);
  }

  u32 emit();

 private:
  friend class DiagBag;

  DiagnosticBuilder(DiagBag* bag,
                    i18n::Language language,
                    Diagnostic diagnostic);

  template <i18n::Key K, typename... Args>
  std::string compose(Args&&... args) const {
    fmt::memory_buffer out;
    i18n::format_to<K>(std::back_inserter(out), language_,
                       std::forward<Args>(args)...);
    return std::string(out.data(), out.size());
  }

  std::string_view own(std::string_view text);

  DiagBag* bag_;
  i18n::Language language_;
  Diagnostic diagnostic_;
  std::string message_;
  std::vector<std::unique_ptr<std::string>> strings_;
  std::vector<Annotation> related_;
  std::vector<Note> notes_;
  std::vector<Suggestion> suggestions_;
  std::vector<std::vector<TextEdit>> suggestion_edits_;
  std::optional<Hint> details_;
  bool emitted_ = false;
};

}  // namespace diag
