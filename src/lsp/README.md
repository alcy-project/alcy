# lsp

The language server: `alcy lsp` speaks LSP over standard input and
output by default. `--transport=tcp --host=127.0.0.1 --port=N` serves
one connection over a loopback socket instead. Only loopback hosts are
accepted in TCP mode; the server has no authentication. The module is a
library over the toolchain rather than a stage of the compiler, so it
owns no analysis of its own:

- `frame.{h,cc}` is the base protocol: a `Content-Length` header and
  a JSON-RPC payload per frame.

- `transport.{h,cc}` reads and writes those frames over either a
  descriptor pair or one socket, and buffers the reads. The socket is
  owned by the caller; `src/tcp/` owns the socket itself.

- `document.{h,cc}` holds the open buffers, applies incremental
  changes in protocol order, and maps LSP positions to byte offsets.

- `folding.{h,cc}` folds every multi-line brace pair and every run of
  comments on adjacent lines, from the lossless CST.

- `analysis.{h,cc}` owns one checked reading of a package: the frontend
  context and the checked artifact it produced. Every semantic feature
  reads its own buffer through a `DocumentAnalysis` view; an import
  reaching a sibling module is resolved against that sibling's source.

- `will_rename.{h,cc}` answers `workspace/willRenameFiles` with the edits
  a module rename needs: `use` and qualified paths plus the `[modules]`
  list of the manifest. `workspace/didRenameFiles` refreshes the analyses
  after the client has moved the files.

- `workspace.{h,cc}` maps URIs to paths, finds the nearest `alcy.toml`,
  and fingerprints everything that can invalidate a package's reading.

- `analysis_cache.{h,cc}` keys those readings by package root and that
  fingerprint, so a request for a buffer whose package did not change
  reuses the previous reading.

- `ast_query.{h,cc}` names the span a declaration's name occupies,
  shared by hover and navigation.

- `code_actions.{h,cc}` returns the lint repairs that intersect a
  range, mapping each repair to the LSP quickfix or refactor kind.

- `highlights.{h,cc}` marks the declaration and every resolved use of
  the name under the cursor, and answers the ranges linked editing
  should change together.

- `completion.{h,cc}` offers the names visible from the buffer's module,
  plus the keywords from the lexer's frozen table, filtered by the prefix
  the cursor typed.

- `diagnostics.{h,cc}` renders the shared package reading's diagnostic
  bag, filtered to one buffer's spans, so a compiler error and a lint
  finding arrive from the same pass. Pull results carry the package
  fingerprint so a sibling's edit cannot leave a stale result behind.

- `formatting.{h,cc}` returns the `alcy_fmt` edit that canonicalizes a
  buffer, or none when the buffer already has that layout. A range request
  returns the minimal edit that intersects the requested range.

- `inlay_hints.{h,cc}` shows the inferred type of a binding that wrote
  none, and the size, alignment, and field offsets of every struct or
  enum, from the checked package.

- `hover.{h,cc}` reads the checked package once and renders what the
  cursor is on: a declaration's layout or signature, a field or
  variant's place in it, and the type an expression or a written type
  resolved to.

- `layout.{h,cc}` reads a struct's or enum's size, alignment, and
  field or variant offsets from the checked package (`ir::type_layout`),
  and renders them for hover markdown and for the `alcy/layout` request.
  The request takes a `textDocument` and a `position` anywhere inside the
  declaration, and answers `null` when no declaration holds it:

  ~~~text
  { kind: "struct" | "enum", layout: <declaration's layout> }
  ~~~

  A struct layout is `{ name, size, align, generic, fields }`, where each
  field is `{ name, type, offset, size, align }`. An enum layout is
  `{ name, size, align, generic, discriminant_size, payload_offset,
  payload_size, payload_align, variants }`, where each variant is
  `{ name, tag, offset, size, fields }`. A generic declaration sets
  `generic` and carries `null` for every number the instantiation would
  decide; `tag` stays a number because the declaration fixes it.

- `navigation.{h,cc}` answers definition and references from the
  checker's recorded resolutions: a use resolves to the
  declaration the checker bound, and the AST supplies a declaration's
  own name when the cursor sits on it.

- `call_hierarchy.{h,cc}` walks the call sites the checker recorded,
  so incoming and outgoing calls are its own reading.

- `type_hierarchy.{h,cc}` reads specs as supertypes and their impls as
  subtypes.
  beside the binding and layout hints it already shows.

- `code_lens.{h,cc}` counts each declaration's references in one pass
  over the reference table, tagged with a stable kind. The provider
  advertises `resolveProvider: false`, so a lens is complete in the
  first answer.

- `workspace_symbols.{h,cc}` searches the outline of every source file in
  the packages the open documents belong to, so quick open spans modules
  the client has not opened.

- `rename.{h,cc}` renames the name under the cursor, editing the
  segments the checker named.
  so a variable of struct type jumps to the struct, and the methods that
  implement a spec.

- `selection.{h,cc}` grows a selection from the word under the cursor
  through the syntax nodes the compiler parsed to the whole buffer.

- `semantic_tokens.{h,cc}` classifies every token the lossless lexer
  reads; an identifier's kind is what the checker resolved it to, a
  range request answers only the tokens a viewport covers, and a delta
  request answers the edit since the client's last result.

- `signature.{h,cc}` reads the call the cursor sits in, follows the
  recorded target to its signature, and names the argument position.

- `protocol.{h,cc}` holds the JSON a position and a range are spelled
  as, so diagnostics, formatting, and the outline cannot disagree.

- `symbols.{h,cc}` builds the outline from the compiler's parse: the
  AST's items, with struct fields, enum variants, and impl or spec
  members as children.

- Decided types are rendered by `ir/type_display.cc`; hover, completion,
  inlay hints, and layout ask it for the source spelling.
  workspace report over every open document, and skips an unchanged
  buffer the client already holds.

- `server.{h,cc}` routes the methods and owns the session lifecycle;
  `lsp.{h,cc}` is the entry point the cli calls.

The unit project drives framing, position mapping, diagnostics, the
layout engine, hover, inlay hints, navigation, completion, signature
help, the cache, a quick fix, semantic tokens, highlights, selection
ranges, rename, the outline, and folding directly.
`tools/check_lsp.py` runs a
session against the built binary and asserts the handshake, a published
diagnostic, a formatting edit, the outline, both kinds of fold, a
definition and its references, a completion and a signature, an inlay
hint, and the layout both hover and `alcy/layout` return. It also
runs the handshake over a TCP connection, which is the check CI asks.

## Notes

Standard output is protocol only. A debug message belongs on standard
error, and the server writes none today.

Positions are zero-based; characters use the encoding the client
negotiated at initialize (UTF-16 or UTF-8), while the compiler reports
byte offsets.
`PositionIndex` is the single translation point. `Document::apply`
patches its line starts for the edited range through `apply()` instead
of rescanning the whole buffer; a full replacement still calls `reset`.
The same index answers byte-offset and position queries for every
feature.

The frontend reads the whole package the manifest declares, with open
buffers standing in for the files on disk. Diagnostics and the semantic
features read that same resolved tree; a buffer without a manifest keeps
the single-file entry, as does a staged standard-library source.

The checked package also holds the standard library, whose spans
belong to other files. A feature compares a span against the cursor
only when its file is the buffer the request opened, or a name from
another module would answer for it.

## Plan

The features below are shipped. `docs/roadmap.md` is the fixed 1.0
checklist; it is not a work list.
