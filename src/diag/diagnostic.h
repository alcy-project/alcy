// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <optional>
#include <string_view>

#include "diag/span.h"
#include "diag/stage.h"
#include "fpag/base/numeric.h"

namespace diag {

enum class Severity : u8 {
  Note,
  Warning,
  Error,
};

// A secondary labeled span attached to a Diagnostic (e.g. "defined here",
// "expected because of this call"). Message may be empty.
struct Label {
  Span span;
  std::string_view message;
};

// What a repair is for, so an editor can group quick fixes apart from
// refactors from a plain fix.
enum class FixKind : u8 { QuickFix, Refactor };

// A machine-applicable repair to the source: replace the bytes the span
// covers with the replacement, which is empty to delete them. A producer
// attaches one only when it is sure of the repair, because a client
// applies it without asking.
struct Fix {
  Span span;
  std::string_view replacement;
  FixKind kind = FixKind::QuickFix;
};

// A structured payload a reader acts on without parsing the message.
// The compiler renders nothing for it; the LSP copies it into
// `Diagnostic.data`, where a quick fix reads the name it carries.
struct Hint {
  enum class Kind : u8 {
    // The finding is about a standard-library member `text` names, so a
    // manifest without the dependency can add it.
    StdDependency,
  };
  Kind kind = Kind::StdDependency;
  std::string_view text;
};

// A single diagnostic: severity, numeric code, message, one
// primary span, and any number of secondary labels. All strings are views;
// message bytes live in arena storage owned by DiagBag (or are static), and
// spans locate views into source storage owned by SourceManager. Copying a
// Diagnostic is always cheap and never allocates.
struct Diagnostic {
  Severity severity = Severity::Error;
  // Which check produced this, as a component and one of its ids. Empty
  // for a message from outside a check area - a rejected command line, a
  // configuration the check turned down - which renders as `error: `
  // rather than inventing a code nobody allocated. See `stage.h` for the
  // letter each component is written as, and
  // `src/docs/diagnostics.md` for what each check means.
  std::optional<Code> code;
  // A lint rule's name, or empty for a compiler diagnostic. A lint
  // finding reads by name (unused-variable) where a compiler diagnostic
  // reads by code; the code stays for the machine audience and this for
  // the human one. The view must outlive the diagnostic and is always
  // static storage, which is what lets a rule registry name its rules
  // once.
  std::string_view check_name;
  std::string_view message;
  bool has_primary_span = false;
  Span primary_span;
  // Arena-owned array, possibly empty (labels == nullptr when empty).
  const Label* labels = nullptr;
  u32 label_count = 0;
  // A machine-applicable repair, or null when the finding offers none.
  // Arena-owned, like a label's message.
  const Fix* fix = nullptr;
  // A structured hint, or null when the message alone says it all.
  // Arena-owned, like a fix's replacement.
  const Hint* hint = nullptr;
};

// A message with no span and no code: a complaint about a command line, a
// configuration, or a process, where there is no source to point at and no
// check area allocated a number. The severity is then all a reader has to
// go on, which is why the marker says `error: ` rather than inventing a
// code. Most of what a command line reports is one of these.
constexpr Diagnostic message(Severity severity, std::string_view text) {
  return Diagnostic{
      .severity = severity,
      .code = std::nullopt,
      .check_name = {},
      .message = text,
      .primary_span = {},
  };
}

}  // namespace diag
