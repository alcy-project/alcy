# Diagnostics

Alcy diagnostics answer four questions: what failed, where it happened, why it
happened, and how to repair it. The same structured diagnostic produces plain
text, ANSI text, JSON, playground findings, and LSP diagnostics. ANSI color is
only presentation: removing every escape sequence leaves the plain text
unchanged.

## Text layout

A finding opens with its severity, optional code or lint name, and message.
The primary source range follows, with related source ranges grouped by file
and source position:

```text
error[EF001]: use of moved 'x' in read
  --> src/main.al:4:5
   |
 2 |     consume(x)
   |             - value moved here
 3 |     ...
 4 |     use(x)
   |     ^ value used here after move
   |
   = help: clone the value before moving it
```

`^` marks the primary annotation and `-` a related annotation. Labels on the
same source line share a snippet. Multi-line spans show both endpoints and at
most eight source lines, with an omission count when lines are elided. Long
lines are windowed to 120 terminal cells and marker runs to 80 cells; the JSON
range is never clipped.

Notes and help appear below source snippets as `= note:` and `= help:`. A
suggestion has its own help message and, for a single-line replacement, a
preview of the repaired line. Multiple suggestions are alternatives. Each
suggestion's edits form one atomic set and do not overlap.

If the diagnostic arena cannot retain all context, the finding keeps its core
message and says `additional context could not be stored`. A suggestion is
always retained or dropped as a whole. Diagnostics that cannot be stored at
all are counted in the existing dropped-diagnostic note.

## Inline markup in messages

Diagnostic messages may carry a small inline markup layer, shared with the
site generator: `` `code` ``, `**strong**`, and `*emphasis*`. A code span
prints verbatim apart from the markers; a backslash escapes one byte. There
is no block markup inside a message. Unmatched markers read as literal
text.

The renderer consumes the markup in every mode. In a terminal with color,
`code` is drawn in cyan, `**strong**` in bold, and `*emphasis*` in italic.
With color off, the markers simply disappear; the text is otherwise the same
as colored output with its escape sequences removed. Editors consume the
JSON envelope, whose `message` keeps the raw markup so a reader can decide
what to do with it; the LSP path sends the same text.

## Origins

Not every diagnostic has a source span. An origin is explicit and has one of
these kinds:

- **Text**: a document and optional byte range. A missing range refers to the
  whole document, such as a manifest missing a required key.
- **Argument**: an exact `argv` token and zero-based index, including `argv[0]`.
  Alcy does not reconstruct a shell command to draw a caret.
- **Path**: a filesystem path, operation, and optionally a stable I/O error
  category and system detail.
- **Configuration**: a target, backend, output kind, profile, linker, or output
  selected by default, fallback, or inference. An explicitly supplied setting
  instead points to its argument or text declaration.
- **Process**: an external tool, argv array, exit status, output path, and
  bounded captured output. Tool output is preserved as output rather than
  reinterpreted as Alcy diagnostics.

A diagnostic without a meaningful origin has no location line. Alcy does not
invent `UNKNOWN_FILE:0`, `file:1:1`, or an EOF range to fill one.

## Positions and paths

The byte range is authoritative. JSON and text locations derive one-based
lines and Unicode scalar columns from it; a tab counts as one source column.
Caret alignment is a separate calculation using terminal display cells,
combining characters, wide characters, and tab stops. Line endings include LF,
CRLF, and lone CR. Invalid UTF-8 cannot stop the renderer.

LSP positions remain independent: they use the encoding negotiated with the
editor, normally UTF-16.

Mapped paths are shown relative to the invocation's working directory when
they lie beneath it, and absolute otherwise. Path separators are `/`. Virtual
sources such as standard input, embedded standard-library files, generated
sources, and the playground keep their logical names. The CLI captures the
working directory once and passes it to the renderer; the renderer does not
read the environment or resolve symlinks.

## JSON version 2

The `--json` envelope and the playground's diagnostics array use the same
version 2 diagnostic objects. Each object always contains `severity`, `code`,
`check_name`, `message`, `primary`, `related`, `notes`, `suggestions`,
`details`, and `incomplete`. A missing code, check name, primary, or details is
`null`; the three collections are arrays even when empty.

`code` contains `component` and `id`, so a consumer never parses the displayed
code or message. `primary` and each related annotation contain an `origin` and
optional message. Related annotations also have a `role` of `context` or
`evaluation`. Text origins and edits carry `byte_offset` and `byte_length`,
plus derived start and end line/column objects when the source is available.
Process output records its byte count and whether it was truncated.

Consumers match on codes, origins, and edits rather than localized text. JSON
does not duplicate a rendered text form, and there is no separate agent-only
format. Argument-parse failures also produce version 2 when `--json` is
recognized; help and version output remain text.
