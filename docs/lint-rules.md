# Lint rules

This is the catalog for `alcy lint`, a tool of the toolchain - not the
specification of the language. What a program means lives in
[docs/spec/](spec/); how the compiler and the linter are put together
lives in [src/docs/](../src/docs/).

The id is what `.alcy/lint.toml`
addresses under `[rules]`, and what `alcy lint --list-rules`
prints; the default level is what a run uses when the file does not
name the rule. Every rule's level is settable to `allow`, `warn`,
or `deny`, whatever its default, and a rule set to the allow level by
an item's `#[allow]` attribute is silenced the same way for every
rule.

| Id | Default | Reports |
| --- | --- | --- |
| `unused-variable` | warn | a binding no expression reads |
| `unused-mut` | warn | a `mut` binding that is never written |
| `shadow` | allow | a binding that shadows an enclosing one |
| `unreachable-code` | allow | a statement after control leaves the block |
| `unreachable-pattern` | warn | a match arm an earlier arm already covers |
| `while-true` | warn | `while true`, which a `loop` states better |
| `empty-loop` | warn | a `loop` with an empty body |
| `double-negation` | warn | an operator applied to itself |
| `self-comparison` | warn | a comparison whose operands are one expression |
| `nested-if` | warn | an `if` whose only statement is another `if` |
| `needless-bool` | warn | an `if` whose branches return true and false |
| `useless-cast` | warn | a cast to the type the value already has |
| `float-equality` | allow | an equality test on floating-point values |
| `needless-borrow` | warn | a borrow of a dereference that is the reference |
| `lossy-cast` | allow | a cast that narrows the value's scalar type |
| `negative-to-unsigned` | warn | a negative literal cast to an unsigned type |
| `bool-comparison` | warn | a bool compared with a true or false literal |
| `dead-code` | allow | a function no call in the package reaches |
| `unused-field` | allow | a struct field no expression reads |
| `unused-variant` | allow | an enum variant nothing constructs |
| `misordered-members` | allow | a pub member below a private one |
| `missing-docs` | allow | a `pub` item without a doc comment |
| `too-many-arguments` | warn | a function above `max-args` parameters |
| `unused-import` | warn | an import no path in the module names |
| `redundant-import` | warn | an import the prelude already provides |
| `unused-allow` | warn | an `#[allow]` entry that silences nothing |

## Why some rules are off by default

Two rules are off by default, for different reasons.
`unreachable-code` duplicates the lowering pass, which already warns
`WD003` for the same statement; a run that lints without lowering opts
in, and a run that lowers sees the finding twice if it does. `dead-code`
has no compiler counterpart, and a package in progress always has
functions waiting for their first caller, so it waits to be asked.
`float-equality` is opt-in because comparing floats exactly is
sometimes the point; the rule reports the comparison that is usually a
mistake, not every one. A rule that suppresses a
false positive is preferred to one that guesses: `unused-mut` counts a
method receiver as a write, because the syntax does not say whether the
receiver is taken newly exclusively.

## What each rule reads

`unused-variable`, `unused-mut`, and `shadow` read the binding
table the engine builds once per module: every binding with the
expressions that use it, its mutations, and what it shadows. The
table exists only when an enabled rule asks for it.

`unused-field` reads the field names the walk records. A field is read
when a projection or a destructuring pattern names it; the
constructor's initializer is a write and does not count, which is the
question the rule answers. A `pub` field is the package's surface and
is never reported; the struct's own `pub` does not make every field
one.

`dead-code` reads the checker's call graph, not the source: a finding
is a private function whose (module, signature) pair no recorded call
target names. The entry point, `pub` declarations, and spec
implementations are the surface the rule keeps out of the question; the
goal package alone is read, so the toolchain's own functions are never
findings. Liveness is per signature, not per path: the checker records
a call target without the function it sits in, so a helper reached only
from an uncalled function stays live. The rule under-reports rather than
claim a chain it cannot prove. It is opt-in because a package in
progress always has functions waiting for their first caller.

`unreachable-pattern` reads a match's arms in order. Once an arm's
pattern matches anything - a wildcard, or one of the two bindings the
parser makes of a lone underscore-or-lowercase name - every arm below
it is dead, and each is reported with a note pointing at the arm that
covers it. A guarded arm covers nothing, because the guard tests after
the pattern binds. The parser is what makes the set exact: an uppercase
or qualified name is a unit variant rather than a binding, so `E::A`
and `E::B` do not cover one another. An arm whose literal an earlier
unguarded arm already names is dead too, and is reported with a note at
that first arm; the two spellings are compared as source text, so `1`
and `0x1` stay apart.

`unused-variant` reads the variant names the package's value paths
construct - the last segment of every multi-segment path, `Color::Red`
records `Red`. Matching an arm does not construct, so an enum whose
variants appear only in `match` arms reports them all; the table is
package-wide, because a private enum is only its own module's to
construct anyway. A `pub` enum is the package's surface and is never
reported. It is opt-in beside `dead-code`, for the same reason: a
variant waiting for its first construction is a package in progress.

`unused-import` reads the path heads the walk recorded. An import is
used when the module names its local name as the head of a value path, a
type path, a pattern path, or a struct literal; a `pub use` is a
re-export and an underscore alias imports for resolution's sake, so
neither is reported. The rule removes the import and its line with a
repair.

`redundant-import` reads what resolution recorded: an import that names
exactly what the prelude put in scope is the same import twice, and
removing it changes nothing, because the name stays in scope. A used
import is the redundant one; an import no path names is `unused-import`'s
finding, and an aliased use introduces a new name, so neither is
reported. The rule removes the import and its line with a repair.

`misordered-members` reads a scope as two sections, the pub surface
above and the private storage below, in the three places members live:
a struct's fields, an inherent impl's methods, and the module's own
declarations. A pub member under a private one is reported against
that member, with the first private one noted as where the private
section starts, so the fix - moving the pub members up - is read off
the findings. A spec impl is skipped, because which methods it names
is the spec's decision. It is opt-in: member order is a layout habit,
and the constructor names what it builds, so reordering changes
nothing a caller can see.

The type-based rules read the analyzer's recorded types, not the
source spelling. `types.h` answers what type an expression was checked
at and whether that type is a float or a shared reference; a cast whose
two types are the same, an equality over a float, `&*r` over a shared
reference, a cast from a wider integer or float, and a bool compared
with a true or false literal are the findings. A literal has no type
of its own and a `-` or `~` it wears passes a cast's target down to
the digits, so `5 as isize` and `-5 as isize` write the type rather
than convert the value and neither is reported. `negative-to-unsigned`
reports the counterpart: `-1 as u32` wraps, and the arithmetic beside
it panics on overflow, so the cast is the one place a wrap happens
without a word. The wrap is defined behavior the reader may have meant
exactly as written, so the finding states it and prescribes no
spelling. `double-negation`,
`useless-cast`, `needless-borrow`, and `bool-comparison` also offer a
machine-applicable repair (`ctx.fix`) when the expression they would
put in place binds tightly enough that the regrouping cannot change
the meaning.

`needless-bool` reads the shape the return rule gives an `if`: every branch
must end in `ret`, so `if c { ret true } else { ret false }` is the
condition itself and the swapped pair is its negation. Both branches
returning one literal is a constant and an `if PAT := EXPR` tests a
pattern rather than a value, so neither is reported. The repair writes
`ret c` or `ret !(c)`, parenthesizing the condition because it is any
expression.

`nested-if` collapses the pair it reports: `if a { if b { body } }` is
`if a && b { body }`. Only `||` binds looser than the join, so a
condition that is one is parenthesized and every other reads bare; a
pattern test cannot be joined, so the finding stays without a repair. A
block that holds a statement besides the inner `if` is not reported:
the join would leave that statement out, and it is often what the inner
test reads.

`too-many-arguments` reads its `max-args` option, seven when the file
does not set one.

`missing-docs` reads the doc comments the parser collected: a `pub`
function, struct, enum, spec, static, or constant without one is
reported.

## Repairs

The rules that know the bytes they would write offer a
machine-applicable repair, applied by `alcy lint --fix` without
asking: `double-negation`, `useless-cast`, `needless-borrow`,
`bool-comparison`, `while-true`, `unused-import`, `needless-bool`,
and `nested-if`. A rule offers none when the regrouping could change
the meaning, and a suppressed finding offers none at all.
