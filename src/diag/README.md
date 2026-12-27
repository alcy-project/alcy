# diag

Diagnostics: source locations, structured findings, arena-backed storage, and
presentation.

- `Span` is a half-open byte range `[offset, offset + length)` within one
  source file. Spans never own bytes; they locate views into storage owned
  elsewhere (usually `SourceManager`).
- `Origin` generalizes where a finding points: a text document and optional
  range, an argument, a path, a configuration choice, or an external process.
  It is a trivially-copyable tagged value because `DiagBag` relocates its
  entries without running constructors.
- `Diagnostic` carries an optional primary annotation, ordered related
  annotations, notes, atomic suggestions, optional structured details, and an
  `incomplete` marker for context the arena could not retain.
- `DiagBag` accumulates diagnostics. Indices are append-only except that
  `dedup()` renumbers and `truncate()` drops them, so an index is stable until
  either runs.
- `LineIndex` and `LineCursor` derive one-based lines and Unicode scalar
  columns, including LF, CRLF, and lone CR. Terminal display cells are a
  separate UTF-8 calculation used only for snippet alignment.
- Rendering turns a diagnostic plus a `SourceFetch` callback into
  human-readable text. `RenderOptions` supplies the invocation's path base
  and configuration view explicitly; the renderer never probes the
  environment. A gap of up to two lines between two annotated blocks prints
  as context lines; a longer one prints a bare `...` omission marker, which
  the line numbers on either side already size.

## Entry points

- `DiagBag::emit<i18n::Key::Name>(code, [span,] args...)` ->
  bag index. Never fails. The message, its severity, and its phase come from
  the catalog (`diag::MESSAGE_META`), and the bag's `Language` decides which
  text of it. Every catalog's format string is checked against the arguments
  at compile time. The linter's `emit_named<K>(severity, code, ...)` keeps the
  severity at the site because a rule's level is its configuration's.
- `DiagBag::build<K>(code, [span,] args...)` -> `DiagnosticBuilder`. Add
  primary and related annotations, notes, suggestions, and details, then call
  `emit()` explicitly. The builder preflights the complete payload and copies
  it into the arena in one commit. If it cannot fit, the bag stores the core
  diagnostic and marks it `incomplete` rather than exposing a partial
  suggestion.
- `DiagBag::emit_untranslated(severity, code, [span,] format, args...)` and
  `build_untranslated(...)` are the corresponding test-only entry points.
  Production messages go through the catalog.
- `DiagBag::at(index)` -> `const Diagnostic*`, `nullptr` when the index names
  no diagnostic. Callers must null-check. `primary_text_span()` returns the
  primary range only when its origin is a ranged text document.
- The legacy `label`, `attach_fix`, and `attach_hint` methods append or copy
  their payload through the same model and mark omitted context `incomplete`.
  New producers should use the builder.
- `render(diag, out, options, fetch, ctx)` - `fetch` is
  `std::optional<SourceText>(*)(FileId, const void*)`; `std::nullopt` renders
  without a snippet, never crashing.

## Input requirements

- A span whose offset runs past the fetched bytes is invalid: the renderer
  prints the raw offset instead of fabricating a line and column.
- Related annotations require a message. A suggestion requires a message and
  at least one non-overlapping edit; multiple suggestions are alternatives,
  not a sequence to apply together.
- `diag::Reported` is the uniform error type for APIs that report through the
  bag: it proves a diagnostic was emitted and carries no payload. Callers key
  exit codes to `DiagBag::has_errors()`, never to the error value.
