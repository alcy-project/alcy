# linter

A static analyzer for alcy, invoked as `alcy lint`. It reads a package
through the compiler frontend (parse, resolve, type-check) and reports
findings that do not stop the compiler: an unused binding, a loop over
`true`, a comparison of a value with itself. The compiler it runs beside
is the authority; the linter adds opinion, never semantics.

The module is a library, not a compiler stage. It depends on the
compiler; the compiler never depends on it. The cli calls
`linter::lint_package` / `linter::lint_single_file`, and the tests call
`linter::lint_source` to lint text without a file.

## Configuration

`.alcy/lint.toml` beside the goal package manifest holds the settings;
an absent file means every rule at its default. Only the goal package
is configured, and only its own modules are linted: staged standard
library sources and path dependencies are skipped.

```toml
# Run lowering and the borrow check after the rules (default true).
# borrow-checks = true

# Report a warning as an error, the CI check (default false).
# deny-warnings = false

# The level a rule not named below uses. One of allow, warn, deny.
level = "warn"

[rules]
# A string is the level; a table adds that rule's options.
unused-variable = { level = "deny", ignore = ["i", "j"] }
missing-docs = "allow"
too-many-arguments = { level = "warn", max-args = 5 }
```

An unknown rule name or level is an error: both are typos. Unknown keys
are ignored, like the other `.alcy/` files. `ignore` lists
names the rule must not report; the binding rules and `unused-import`
read it. A `deny` finding is an error, so `alcy lint` exits non-zero;
a `warn` finding does not change the exit code.

The command line can override a level too: `--allow`, `--warn`, and
`--deny` each take a rule id or `all` and may be repeated. A flag
edits the resolved table after the file is read, so it wins over
lint.toml, and when one rule is named by more than one flag the
loudest level wins. An unknown id is the same error lint.toml
reports, so a run that misspells a rule still fails.

`alcy lint --list-rules` prints the registered rules, their default
levels, and what each reports; it reads no package and stops before any
file is loaded. With `--json` the same table is one JSON document with a
`rules` array, so a tool reads ids and defaults rather than the
aligned text.

`--deny-warnings` reports every finding as an error, the check a CI run
wants: it promotes what fires and does not turn on a rule the config
silenced, so `allow` still means allow. `deny-warnings = true` in the
file is the same thing, and the two add. `--no-borrow-checks` is the
command-line spelling of `borrow-checks = false`, the fast edit loop;
measured on a 61-module package it takes the run from about 29 ms to
about 12 ms, most of it the lowering and borrow tail the rules never
read.

## Suppressing a finding

A rule the package config enables can be silenced at the line that
would report it. A `// alcy-lint-ignore` comment on that line makes the
finding there go away, whatever the rule's level; a list of ids after a
colon narrows it to those rules, and `all` in the list means every
rule. The directive is read at the start of the comment, so a note that
merely mentions it does nothing.

```alcy
fn example() -> i32 {
  unused := 1 // alcy-lint-ignore
  pinned := 2 // alcy-lint-ignore: unused-variable -- held for the debugger
  ret 0
}
```

The line above can silence the next one instead, the spelling for an
item whose finding points at a declaration rather than at an expression:

```alcy
// alcy-lint-ignore-next-line: missing-docs
pub fn api() -> i32 {
  ret 1
}
```

The directive is read from the source bytes beside the finding, not from
a parsed attribute, because the language has no attribute syntax yet.
Every rule reports through the context, so a rule needs no suppression
code of its own and a suppressed finding offers no repair.

## Fixing

`alcy lint --fix` applies the repairs the rules are sure of and then
reports what remains. A pass lints, writes each file's non-overlapping
repairs, and lints again; a repair that overlaps one already applied is
left for a later pass, and the run stops after four - a repair a fifth
pass would have offered, or one the last pass skipped as overlapping,
is not applied and its finding stays in the report. The final pass runs
on the rewritten files, so the findings it prints describe the bytes on
disk, and a denied finding a repair removed does not fail the run. A
file that cannot be written is reported, ends the pass loop, and keeps
its original bytes, so the final pass reports against those.

## Performance

A run is the frontend, the rules, and, unless borrow-checks is false,
the lowering and borrow tail. The rules on a module share one walk, one
binding table, and the name-usage table the walk records; the binding
table is built only when an enabled rule reads it, and so is the usage
table. The tail is most of the cost and the rules do not need it, so
borrow-checks = false stops after analysis for a faster edit loop. The
run then does not report a borrow error, and alcy check remains the
one that runs them all.

## Rules

The rule catalog - every id, its default level, and what each rule
reports, with the notes a reader needs before enabling one - lives in
[docs/lint-rules.md](../../docs/lint-rules.md), the same ids and
defaults `alcy lint --list-rules` prints. This README covers how the
linter works; the catalog covers what it reports.

## Adding a rule

1. Define the rule as a type in `rules/rules.h` - the id lint.toml addresses,
   the default level, the code, and the summary - and one check shape: a
   whole-module `run`, or a `check_expr` / `check_item` / `check_block` hook the
   engine's shared walk dispatches to. Implement it in the `rules/` file that
   already covers its subject - the binding table, checked types, control flow,
   expressions, items, imports, fields, variants, or the call graph - adding a
   file only when the subject is new; the split is by what a rule reads, as the
   Layout section lists. A module rule that needs the binding, name-usage,
   field-usage, or variant-usage table declares `READS_BINDINGS`, `READS_USAGE`,
   `READS_FIELD_USAGE`, or `READS_VARIANT_USAGE`; the engine builds each once
   per module (the variant table package-wide), and only when an enabled rule
   asked. A rule reads `LintContext` - the checked package, the AST, the
   sources, and the resolved setting - and reports through
   `ctx.report<Key>(span, args...)`, which composes the catalog message and
   applies the configured level. `ctx.fix(finding, span, bytes)` attaches the
   repair a client may apply without asking, and `ctx.label` attaches a note.
   The `RuleType` concept holds the type to the shape before anything compiles.
2. Add the message to `src/i18n/messages.def` under `/* linter */`.
3. Add a `LintCode` in `diag_code.h` and the type to the list in
   `rule.cc`. The list's order is the configuration table order, so
   append rather than insert; the registry folds the list into the
   table the runtime reads.
4. Add a case to `src/tests/linter/linter_test.cc` that reaches
   the finding and asserts the name and the span.
5. Document the rule in `docs/lint-rules.md`: a row in the catalog
   table, and a paragraph when a reader needs a caveat before enabling
   it.

## Layout

- `lint.h` / `lint.cc`: the entry points and the file/config loading.
- `engine.h` / `engine.cc`: builds the active rule lists, the
  per-module binding table, and the usage table; dispatches the one
  walk; and counts what the rules emitted.
- `rule.h` / `rule.cc`: the rule table.
- `config.h` / `config.cc`: `.alcy/lint.toml`.
- `context.h`: what one rule run reads and how it reports.
- `walk.h` / `walk.cc`: one traversal with callbacks, for rules that
  only inspect nodes.
- `bindings.h` / `bindings.cc`: the scope-resolving pass that builds
  one binding table per module; `unused-variable`, `unused-mut`, and
  `shadow` read it.
- `types.h` / `types.cc`: the checked-type query the type-based rules
  read, including the conservative answer for a generic body.
- `usage.h` / `usage.cc`: the path heads the walk records for
  `unused-import`.
- `fix.h` / `fix.cc`: collecting a pass's repairs and applying one
  file's edits, which `--fix` drives.
- `rules/`: the rule implementations and their shared declarations.
  `rules.h` holds every rule type; the registry folds them into one
  table. The implementation files group rules by what they read rather
  than one file per rule: `bindings_rules.cc` (the binding table),
  `control_flow_rules.cc` (blocks and loops), `expression_rules.cc`
  (one expression at a time), `type_rules.cc` (checked types),
  `item_rules.cc` (declarations), `import_rules.cc`, `field_rules.cc`,
  and `dead_code_rules.cc` (the call graph).
