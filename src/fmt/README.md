# fmt

The source formatter. It reads Alcy source and writes it back in one
canonical layout.

The formatter is a library, not a compiler stage: the compiler never
depends on it, and it leans on the compiler's lexer alone. The command
line reaches it through `alcy fmt`, which writes the files it is
handed (standard input to standard output when it is handed none) and
reports rather than writes with `--check`.

## Shape

The lossless front end lives in `cst/`, its own module: the tools'
counterpart to `ast/`, built for the linter that will read the same
tree the formatter does.

- `cst/lex`: a lossless token stream. The compiler's lexer already
  reads every token; this layer adds back the comments it treats as
  trivia and keeps the newline-inserted semicolons marked, so the
  layout can tell a spelled separator from a line break.
- `cst/cst`: a concrete syntax tree built from that stream. It nests
  delimiters only, so an input with unbalanced or unexpected tokens
  still becomes a tree; nothing is dropped. A brace is classified by
  the header in front of it, because a run of statements, a list of
  members, and a struct literal lay out differently.

The formatter proper holds the layout side:

- `doc`: a small layout algebra - text, line, group, nest - and a
  renderer that chooses between a flat and a broken rendering for each
  group against the width it was given.
- `token_facts`: the pure decisions over tokens and CST nodes - what an
  error span carries, when two tokens would merge, whether a bracket is
  a delimiter or an operator. No state, just the tree and the source
  bytes, so the rules can be read and tested on their own.
- `printer`: the stateful layout, split into the flow of one line
  (`printer_flow`), the chunking of a file into lines
  (`printer_chunks`), and the run that joins them (`printer`). The
  pieces are private to the class; the files are a reading order, not
  a public surface.
- `formatter`: the public entry point, `format(source, config)`. The
  header is named for the thing the module declares, per the naming
  rule the tree documents.

## Layout

- An expression block (`unsafe { ... }`, `comp { ... }`) and a struct
  literal read on one line while they fit; function and control-flow
  bodies, declarations, and match bodies take a line each, which is
  how the library's own sources read.
- An attribute keeps to its own line, one per line, glued to the item
  it annotates; the one that opens a conditional group stays on the
  group's header line, glued to the brace.
- A semicolon is written only where the newline that replaces it
  would not read back as the same boundary: after a run the lexer
  does not end a statement after (a generic type closing in `>`, a
  `!`) when another line follows, and before a line that starts with
  a continuation token. Elsewhere the line break carries the
  separation, and a spelled-out semicolon drops.
- Comments keep their line and their attachment: one that ends a line
  rides after the code it follows, one on its own line rides before the
  code it introduces.

## Configuration

The layout parameters are injected as a `FormatConfig`. Nothing reads a
file, an environment variable, or a terminal: the tool always passes
`default_format_config()`, so one input lays out the same way on every
machine. A host that wants another width passes its own; the formatter
holds none.

## Properties

- **Idempotent**: formatting formatted output changes nothing.
- **Tolerant**: any byte string becomes a tree, and a construct that
  does not parse is laid out as it was read rather than dropped. No
  input crashes the formatter.

The formatter's properties are the job of its own tests and the
`fuzz_fmt` target; `tools/check_fmt.py` only asks whether the
repository's sources are laid out as the current `alcy fmt` writes
them.
