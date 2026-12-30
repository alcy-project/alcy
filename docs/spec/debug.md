# Debug Information and Build Profiles

A build profile selects the settings a compilation runs with. This page
states the keys, their built-in values, and what a program may observe
of them. How a backend realizes a setting is a capability table the
toolchain documents; the rules below bound what any backend may do.

## Profile keys

A profile is the built-in `debug` or `release`, or a table a package
declares. A key a table does not name keeps the built-in value of the
profile it belongs to: `debug` and a declared profile start from the
`debug` values below, and never inherit `release` values.

| Key | Values | `debug` | `release` |
| --- | --- | --- | --- |
| `opt-level` | `o0`, `o1`, `o2`, `o3`, `os`, `oz` | `o0` | `o2` |
| `debug-info` | `off`, `line`, `full` | `full` | `off` |
| `on-panic` | `abort`, `backtrace` | `abort` | `abort` |
| `overflow-checks` | bool | `true` | `false` |
| `asserts` | bool | `true` | `false` |

`opt-level = "o0"` requests no optimization: neither the pipeline's
passes nor a backend's middle end runs. Every other level requests
optimization, and the level names the amount: `o1` the least, `o3` the
most by way of code size, and `os`/`oz` the levels that trade speed for
size. Which passes a level runs is the backend's capability table; a
level never changes what a program computes, only how it is computed,
and `overflow-checks` and `asserts` keep their own rules under every
level (see `types.md` and `errors.md`).

`debug-info` states how much debug information the emitted object
carries. `off` carries none. `line` carries the line tables a
statement-level debugger steps with: a compilation unit per module,
the file and line of every instruction, and the name and extent of
every function. `full` adds the types and variables: a debugger reads
the type of every value it can name and the location of every local.
A local the optimizer promoted out of its slot may read as unavailable
under `full` when the build asks for promotion back; by default a
`full` build keeps promotion off so the slots stand.
A build that wants line tables under optimization names its own
profile with `debug-info = "line"`.

A level a table or a flag names explicitly is a request the build
either honors or refuses: a backend that cannot carry the requested
level fails the build rather than emitting less. A level that stands
only because a built-in default put it there is lowered to the closest
level the chosen backend and target carry, with a note saying so. The
same rule covers an output kind that cannot carry debug information at
all. The wasm target carries `line` as the module's `name` custom
section: every defined function is named as its source spelled it, so
a stack trace names the frames.

`on-panic`, `overflow-checks`, and the optimizer feature overrides of
the `opt` table keep the meanings `errors.md`, `types.md`, and the
toolchain documents state. `asserts` states whether `debug_assert`
expands to a check: with asserts off the call and both of its
arguments are not evaluated, so a condition or message with side
effects runs only in asserting builds.

An explicit flag overrides the selected profile's key of the same
name. `--optimize on` is `--opt-level o2` and `--optimize off` is
`opt-level o0`; naming both `--optimize` and `--opt-level` is an error.

## Reading the profile in a gate

A `#[when]` gate reads the resolved profile directly, as
`profile.opt_level`, `profile.overflow_checks`, `profile.debug_info`,
`profile.on_panic`, and `profile.asserts` (see `items.md`, "The `when`
gate"). The answers are the values the invocation resolved — built-in
keys, the selected table, and explicit flags combined — so an item
gated on `profile.debug_info == "full"` exists in exactly the builds
that carry full debug information. The optimizer's individual feature
overrides are not gate keys: they tune a build, they do not select
items.
