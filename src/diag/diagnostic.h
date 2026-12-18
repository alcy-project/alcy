// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <optional>
#include <string_view>
#include <type_traits>

#include "diag/origin.h"
#include "diag/span.h"
#include "diag/stage.h"
#include "fpag/base/numeric.h"

namespace diag {

enum class Severity : u8 {
  Note,
  Warning,
  Error,
};

// Legacy producer input. Stored annotations use Origin instead.
struct Label {
  Span span;
  std::string_view message;
};

enum class FixKind : u8 { QuickFix, Refactor };

enum class Applicability : u8 {
  MachineApplicable,
  MaybeIncorrect,
};

struct TextEdit {
  Span span;
  std::string_view replacement;

  friend bool operator==(const TextEdit&, const TextEdit&) = default;
};

struct Suggestion {
  std::string_view message;
  const TextEdit* edits = nullptr;
  u32 edit_count = 0;
  FixKind kind = FixKind::QuickFix;
  Applicability applicability = Applicability::MachineApplicable;

  friend bool operator==(const Suggestion& a, const Suggestion& b);
};

// Legacy producer input for one machine-applicable edit.
struct Fix {
  Span span;
  std::string_view replacement;
  FixKind kind = FixKind::QuickFix;
};

enum class NoteKind : u8 {
  Note,
  Help,
};

struct Note {
  NoteKind kind = NoteKind::Note;
  std::string_view message;

  friend bool operator==(const Note&, const Note&) = default;
};

// A closed, structured payload a reader acts on without parsing the message.
struct Hint {
  enum class Kind : u8 {
    StdDependency,
  };
  Kind kind = Kind::StdDependency;
  std::string_view text;

  friend bool operator==(const Hint&, const Hint&) = default;
};

// All pointers refer to arena-owned arrays and all strings to arena storage or
// static storage. Copying a Diagnostic is cheap and never allocates.
struct Diagnostic {
  Severity severity = Severity::Error;
  std::optional<Code> code;
  std::string_view check_name;
  std::string_view message;
  bool has_primary = false;
  Annotation primary = {};
  const Annotation* related = nullptr;
  u32 related_count = 0;
  const Note* notes = nullptr;
  u32 note_count = 0;
  const Suggestion* suggestions = nullptr;
  u32 suggestion_count = 0;
  const Hint* details = nullptr;
  bool incomplete = false;

  [[nodiscard]] std::optional<Span> primary_text_span() const;
  [[nodiscard]] const Suggestion* first_suggestion() const;
};

static_assert(std::is_trivially_copyable_v<Diagnostic>);

constexpr Diagnostic message(Severity severity, std::string_view text) {
  return Diagnostic{
      .severity = severity,
      .code = std::nullopt,
      .check_name = {},
      .message = text,
  };
}

}  // namespace diag
