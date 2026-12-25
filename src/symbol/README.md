# symbol

Symbol mangling for linker-visible names.

Every symbol the compiler defines is encoded deterministically
(`_A` + version + kind + path + generics; a length is a maximal digit
run, unambiguous because every payload it counts is an identifier the
lexer's own rule spelled), so a source name can never collide with a
C library entry point or with another package's symbol. Foreign names
pass through untouched.

## Entry points

- `mangle(signature, types, strings)` -> encoded name. Inputs always
  come from lowering, whose names are identifiers the lexer spelled;
  the encoding is total over those.
- `runtime_symbol(path)` -> encoded name for the compiler's own runtime
  entries (kind `r`, no type information). Never produced from source.
- `demangle(text)` ->
  `base::Result<Demangled, DemangleError>`: `NotAlcySymbol` for a
  missing prefix, `UnknownVersion` for a version mismatch,
  `Malformed` for truncated, undecodable, or trailing-byte bodies.
  Never partially decodes.
- `display(type)` renders a decoded type in source spelling for
  diagnostics.

## Input requirements

- Mangled text from untrusted sources (object files, user input)
  must go through `demangle`, never a partial hand-parse: version
  and shape disagreements are errors, not best-effort output.
