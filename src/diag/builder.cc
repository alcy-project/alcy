// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "diag/builder.h"

#include <memory>
#include <span>
#include <utility>
#include <vector>

#include "debug/check.h"
#include "debug/dcheck.h"
#include "diag/bag.h"
#include "diag/diagnostic.h"
#include "diag/origin.h"
#include "i18n/language.h"

namespace diag {

namespace {

bool edits_overlap(const TextEdit& a, const TextEdit& b) {
  if (a.span.file != b.span.file) {
    return false;
  }
  if (a.span.offset == b.span.offset) {
    return true;
  }
  const u64 a_begin = a.span.offset;
  const u64 b_begin = b.span.offset;
  const u64 a_end = a_begin + a.span.length;
  const u64 b_end = b_begin + b.span.length;
  if (a.span.length == 0) {
    return a_begin > b_begin && a_begin < b_end;
  }
  if (b.span.length == 0) {
    return b_begin > a_begin && b_begin < a_end;
  }
  return a_begin < b_end && b_begin < a_end;
}

bool edits_are_disjoint(std::span<const TextEdit> edits) {
  for (usize i = 0; i < edits.size(); ++i) {
    for (usize j = i + 1; j < edits.size(); ++j) {
      if (edits_overlap(edits[i], edits[j])) {
        return false;
      }
    }
  }
  return true;
}

}  // namespace

DiagnosticBuilder::DiagnosticBuilder(DiagBag* bag,
                                     i18n::Language language,
                                     Diagnostic diagnostic)
    : bag_(bag),
      language_(language),
      diagnostic_(diagnostic),
      message_(diagnostic.message) {
  diagnostic_.message = message_;
}

DiagnosticBuilder::DiagnosticBuilder(DiagnosticBuilder&& other) noexcept
    : bag_(other.bag_),
      language_(other.language_),
      diagnostic_(other.diagnostic_),
      message_(std::move(other.message_)),
      strings_(std::move(other.strings_)),
      related_(std::move(other.related_)),
      notes_(std::move(other.notes_)),
      suggestions_(std::move(other.suggestions_)),
      suggestion_edits_(std::move(other.suggestion_edits_)),
      details_(other.details_),
      emitted_(other.emitted_) {
  diagnostic_.message = message_;
}

DiagnosticBuilder& DiagnosticBuilder::operator=(
    DiagnosticBuilder&& other) noexcept {
  if (this == &other) {
    return *this;
  }
  bag_ = other.bag_;
  language_ = other.language_;
  diagnostic_ = other.diagnostic_;
  message_ = std::move(other.message_);
  strings_ = std::move(other.strings_);
  related_ = std::move(other.related_);
  notes_ = std::move(other.notes_);
  suggestions_ = std::move(other.suggestions_);
  suggestion_edits_ = std::move(other.suggestion_edits_);
  details_ = other.details_;
  emitted_ = other.emitted_;
  diagnostic_.message = message_;
  return *this;
}

std::string_view DiagnosticBuilder::own(std::string_view text) {
  if (text.empty()) {
    return {};
  }
  strings_.push_back(std::make_unique<std::string>(text));
  return *strings_.back();
}

DiagnosticBuilder& DiagnosticBuilder::primary(Origin origin,
                                              std::string_view message) {
  DCHECK(!emitted_);
  diagnostic_.has_primary = true;
  diagnostic_.primary = Annotation{origin, own(message)};
  return *this;
}

DiagnosticBuilder& DiagnosticBuilder::primary(Span span,
                                              std::string_view message) {
  return primary(text_origin(span), message);
}

DiagnosticBuilder& DiagnosticBuilder::related(Origin origin,
                                              std::string_view message,
                                              AnnotationRole role) {
  DCHECK(!emitted_);
  DCHECK(!message.empty());
  related_.push_back(Annotation{origin, own(message), role});
  return *this;
}

DiagnosticBuilder& DiagnosticBuilder::related(Span span,
                                              std::string_view message,
                                              AnnotationRole role) {
  return related(text_origin(span), message, role);
}

DiagnosticBuilder& DiagnosticBuilder::note(std::string_view message) {
  DCHECK(!emitted_);
  DCHECK(!message.empty());
  notes_.push_back(Note{NoteKind::Note, own(message)});
  return *this;
}

DiagnosticBuilder& DiagnosticBuilder::help(std::string_view message) {
  DCHECK(!emitted_);
  DCHECK(!message.empty());
  notes_.push_back(Note{NoteKind::Help, own(message)});
  return *this;
}

DiagnosticBuilder& DiagnosticBuilder::suggestion(
    Suggestion suggestion,
    std::span<const TextEdit> edits) {
  DCHECK(!emitted_);
  DCHECK(!suggestion.message.empty());
  DCHECK(!edits.empty());
  CHECK(edits_are_disjoint(edits));
  suggestion.message = own(suggestion.message);
  std::vector<TextEdit> copied;
  copied.reserve(edits.size());
  for (const TextEdit& edit : edits) {
    copied.push_back(TextEdit{edit.span, own(edit.replacement)});
  }
  suggestion_edits_.push_back(std::move(copied));
  suggestions_.push_back(suggestion);
  return *this;
}

DiagnosticBuilder& DiagnosticBuilder::details(Hint hint) {
  DCHECK(!emitted_);
  hint.text = own(hint.text);
  details_ = hint;
  return *this;
}

u32 DiagnosticBuilder::emit() {
  DCHECK(!emitted_);
  if (emitted_) {
    return bag_->size();
  }
  emitted_ = true;
  diagnostic_.message = message_;
  diagnostic_.related = related_.data();
  diagnostic_.related_count = static_cast<u32>(related_.size());
  diagnostic_.notes = notes_.data();
  diagnostic_.note_count = static_cast<u32>(notes_.size());
  diagnostic_.suggestions = suggestions_.data();
  diagnostic_.suggestion_count = static_cast<u32>(suggestions_.size());
  for (u32 i = 0; i < diagnostic_.suggestion_count; ++i) {
    suggestions_[i].edits = suggestion_edits_[i].data();
    suggestions_[i].edit_count = static_cast<u32>(suggestion_edits_[i].size());
  }
  diagnostic_.details = details_.has_value() ? &*details_ : nullptr;
  return bag_->append_rich(diagnostic_);
}

}  // namespace diag
