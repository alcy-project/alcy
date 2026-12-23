# i18n

The message catalog: the languages the compiler reports in, and the
text of every message it can print.

- `Language` is the set of languages, and `LANGUAGE_TAGS` names each one
  by the tag `--lang` takes. Tags are lowercase kebab-case and match
  exactly. Nothing reads the environment: `LANG` and `LC_ALL` belong to
  the shell, and a compiler whose output language depends on them is a
  different compiler on every machine.
- `Key` is one identity per message, named by the message rather than by
  the diagnostic code it is reported under, because several registered
  codes carry more than one wording. The ordinal is an index into every
  catalog and into `diag::MESSAGE_META`, which is where a message's
  severity and phase live; the enum is as wide as the catalog needs it
  to be. A message two phases spell alike is two keys - one per phase -
  so the catalog's severity and phase stay a function of the key.
- `messages.def` holds the texts and, per message, the severity and
  the phase it is reported with. It is a list, not a table: the key
  enum, every language's table, the severity/phase table, and the
  completeness check are all generated from it, so they cannot
  disagree.
- `format_to<K>` composes a message and checks the format string of
  *every* catalog against the call site's arguments at compile time. A
  missing translation is a build error.
- `text<K>` is for a message with no arguments. A message that grows a
  placeholder stops compiling there.
- `format<K>` returns the composed message as a `std::string`, for the
  cli, which renders text rather than appending it. `format_to<K>` takes
  any output iterator fmt can write into.

## Adding a message

1. Add the entry to `messages.def` under its module's section, named
   after what is wrong, with the severity and the phase it is reported
   with. The diagnostic code stays at the call site.
2. Emit it with `DiagBag::emit<Key::Name>(code, args...)`; a message
   reported at a place takes its span before the arguments
   (`emit<Key::Name>(code, span, args...)`). A lint uses
   `emit_named<Key::Name>(severity, code, check_name, span, args...)`,
   because a rule's level is its configuration's.

Changing a text is step 1 alone. Renaming a key invalidates every
translation of it, so a name is not changed to tidy up.

## Inline markup in message texts

A message may carry the small inline markup layer the diagnostics
renderer and the site generator share: `` `code` `` around code, and
`**strong**` / `*emphasis*` for the rare emphasis that needs it. Code
spans hold their text verbatim -- no nested markup -- and a backslash
escapes one byte. There is no block markup: a diagnostic message is one
line by construction.

The rules the renderer and the site agree on:

- Code is quoted with backticks, never with single quotes; an
  apostrophe in prose (`a message's own words`) is not markup.
- Raw terminal escapes (SGR, OSC) never appear in a message. Color is
  the renderer's decision; the catalog states meaning only.
- Interpolated arguments are data, not markup: the renderer parses the
  composed text, so a value that happens to carry a backtick is printed
  as it came. The balanced-markup test below keeps authored messages
  from starting a span they never close.
- The JSON envelope and the LSP carry the message as written, markup
  included; only terminal output consumes it.
- A translation must keep the markup of its source and keep it
  balanced; the same check runs over every catalog.

The balance of the markers is enforced, not trusted:
`every catalog message carries balanced inline markup` in the i18n
tests walks each generated table. The result line's own texts (scaffold
receipts and count words) are the one exception: the result line is
laid out by the cli, not rendered as a diagnostic, so those messages
carry no markup.

## Adding a language

1. Add `Xx` to `Language` and its tag to `LANGUAGE_TAGS`.
2. Add `lang/xx_yy.def` with `ALCY_I18N_FOREACH_KEY_XX_YY`, listing
   every key of the canonical list in the same order.
3. Add the language to `ALCY_I18N_FOREACH_LANGUAGE`.

The build rejects a catalog that misses a key, reorders one, or names a
key that does not exist. There is no fallback: a language reaches
`--lang` only when its catalog is complete.

Not messages: the JSON document's field names and machine values, the
units a measurement is written in (`KiB`, `ms`), flag spellings, and the
diagnostics of the developer (`DLOG`, `DCHECK`, `UNREACHABLE`).

The data source is an in-tree X-macro while there is one language and no
external translators. The seam is `Key` and `format_to<K>`: moving the
texts to `lang/<tag>.toml` with a generator that emits the same tables
changes this module and no call site.
