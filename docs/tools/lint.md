# `alcy lint`

Static analyzer for Alcy source. `lint` reads a package or project the same way
the compiler does - parse, resolve, type-check - and adds opinion on
top: style choices the language has no rule for, design conventions,
maintainability reads. The compiler decides whether code is correct;
`lint` decides whether code is good enough to keep without comment.

## Usage

```console
$ alcy lint [--manifest FILE] [--fix] [--list-rules]
           [--deny-warnings] [--allow RULE]... [--warn RULE]...
           [--deny RULE]... [--no-borrow-checks] [--mod MODULE]...
           [DIR]...
```

Each `DIR` names a package or a project (default: the current
directory), and a project is linted member by member. Several
directories may be named; each is linted in turn. A `.al`-suffixed
positional is rejected - `lint` reads a package, not a single file.
`--manifest <file>` reads the goal package's manifest from that file;
the root stays where the run found it, and paths in it resolve against
the root (see [build](build.md)). `--mod MODULE` narrows the report to
the named modules (repeatable, `[modules]` spelling); the lint itself
still covers the whole project, and the scope keeps the named modules
and everything nested under them. `--mod` applies to one root.

## Configuration

`.alcy/lint.toml` beside the goal package's manifest holds the settings.
An absent file means every rule at its default; a present one configures
the goal package alone (the staged standard library and path dependencies
are skipped).

```toml
# Run lowering and the borrow check after the rules (default true).
borrow-checks = true

# Report a warning as an error, the CI check (default false).
deny-warnings = false

# The level a rule not named below uses. One of allow, warn, deny.
level = "warn"

[rules]
# A string is the level; a table adds that rule's options.
unused-variable = { level = "deny", ignore = ["i", "j"] }
missing-docs = "allow"
too-many-arguments = { level = "warn", max-args = 5 }
```

An unknown rule name or level is an error. Unknown keys are ignored, like the
other `.alcy/` files. `ignore` lists names a rule must not report; the binding
rules, `unused-import`, and `redundant-import` read it. A `deny` finding makes
`lint` exit non-zero; `warn` does not change the exit code.

## Command-line overrides

`--allow`, `--warn`, and `--deny` each take a rule id or `all`, and
are repeatable. They edit the resolved table after the file is read,
so a flag wins over lint.toml. When two flags name the same rule, the
loudest level wins. `--deny-warnings` promotes every finding to an
error (a silenced rule stays silenced). `--no-borrow-checks` skips the
lowering and borrow tail after analysis, the fast edit loop; `alcy
check` is the one that runs them all.

`--list-rules` prints the registered rules, their default levels, and
what each reports, and stops without reading a package or running any
file. With `--json`, the same table is one JSON document with a
`rules` array.

## Suppressing a finding

A rule can be set to the allow level for one item with the `#[allow]`
attribute, which names the rules and says why each is silent there:

```alcy check
#[allow("unused-variable", reason = "held for the debugger")]
fn example() -> i32 {
  unused := 1
  ret 0
}
```

The reason is required and must not be empty. The attribute covers the
item's signature and body, and one on an impl block or a struct covers
what is inside; it wins over `lint.toml` and over `--deny-warnings`
for that subtree. An entry naming an unknown rule is an error, and one
that silences nothing is reported as `unused-allow`. Suppressing a
finding offers no repair.

## Repairs

`alcy lint --fix` applies the repairs rules are sure of, re-lints,
and reports what remains. A repair that overlaps one already applied
is left; the run stops after four passes. A denied finding a repair
removed does not fail the run. A file that cannot be written is
reported and stops the loop; the final pass is on the rewritten
bytes.

## Observed output

```console
$ alcy lint
Summary   1 file linted, 1 finding  (3.29 ms, 71.1 MiB peak)
```

The finding itself is on standard error:

```text
warning[EL010]: unused variable: unused
 --> main.al:2:3
  |
2 |   unused := 42
  |   ^^^^^^ if this is intentional, prefix the name with an underscore
```

Findings under `--json` are entries in the envelope's `diagnostics`
array. Each carries `check_name` with the rule's id.

```console
$ alcy lint --json
{"version":2,"command":"lint","status":"ok","outcome":"linted","cache":"off","configuration":{"target":"host","backend":"direct","output_kind":"executable","profile":"debug","linker":null,"output":null},"summary":"Summary   1 file linted, 1 finding  (3.75 ms, 72.8 MiB peak)","output_path":null,"subject":"1 file linted, 1 finding","stats":{"files":1,"modules":1,"functions":0,"findings":1,"fixes":0,"tests":0,"test_failures":0,"test_ended_early":false,"output_bytes":0,"wall_ns":3745283,"peak_memory_bytes":76365824},"diagnostics":[{"severity":"warning","code":{"component":"lint","id":10},"check_name":"unused-variable","message":"unused variable: unused","primary":{"origin":{"kind":"text","file":"main.al","range":{"byte_offset":21,"byte_length":6,"start":{"line":1,"column":22},"end":{"line":1,"column":28}}},"message":null},"related":[{"role":"context","origin":{"kind":"text","file":"main.al","range":{"byte_offset":21,"byte_length":6,"start":{"line":1,"column":22},"end":{"line":1,"column":28}}},"message":"if this is intentional, prefix the name with an underscore"}],"notes":[],"suggestions":[],"details":null,"incomplete":false}]}
```

Exit code is `0` for warnings, `9` for a denied finding, lint read
failure, or a `--deny-warnings` promotion.

## Rules

| Id | Default | Reports |
| --- | --- | --- |
| `unused-variable` | warn | a binding no expression reads |
| `unused-mut` | warn | a `mut` binding that is never written |
| `shadow` | allow | a binding that shadows an enclosing one |
| `unreachable-code` | allow | a statement after control leaves the block |
| `unreachable-pattern` | warn | a match arm an earlier arm already covers |
| `while-true` | warn | `while true`, which `loop` states better |
| `empty-loop` | warn | a `loop` with an empty body |
| `double-negation` | warn | an operator applied to itself |
| `self-comparison` | warn | a comparison whose operands are one expression |
| `nested-if` | warn | an `if` whose only statement is another `if` |
| `needless-bool` | warn | an `if` whose branches return true and false |
| `useless-cast` | warn | a cast to the type the value already has |
| `float-equality` | allow | an equality test on floating-point values |
| `needless-borrow` | warn | a borrow of a dereference that is the reference |
| `lossy-cast` | allow | a cast that narrows the value's scalar type |
| `bool-comparison` | warn | a bool compared with a true or false literal |
| `dead-code` | allow | a function no call in the package reaches |
| `unused-field` | allow | a struct field no expression reads |
| `unused-variant` | allow | an enum variant nothing constructs |
| `missing-docs` | allow | a `pub` item without a doc comment |
| `too-many-arguments` | warn | a function above `max-args` parameters |
| `unused-import` | warn | an import no path in the module names |
| `redundant-import` | warn | an import the prelude already provides |

See [the Linter README](../../src/linter/README.md) for the in-depth
explanations of what each rule reads; `.alcy/lint.toml` entries are
the same ids shown by `--list-rules`.

## Exit codes

| Code | Meaning |
| --- | --- |
| 0 | no finding, or warnings only |
| 9 | a denied finding fired, or the input could not be read |

## See also

- [`alcy fmt`](fmt.md) - layout owned by the compiler
- `alcy lint --help` - the synopsis for this build
