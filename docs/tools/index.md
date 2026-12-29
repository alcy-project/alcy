# Alcy command reference (Tools)

The [README](../../README.md) calls `alcy` one command for the whole
development loop. This page is that claim in detail: every subcommand,
and the parts of the command line they all carry. The compiler and the
tools that read its sources are one binary and one version, so there is
no separate formatter, linter or language server to install. Each verb
has its own page of flags, positionals, exit codes, and examples; the
language itself is described in the [specification](../spec/overview.md)
and is not repeated here.

## Commands at a glance

| Command | Purpose |
| --- | --- |
| `alcy build` | Build a package or project; emit an object, an executable, or the IR |
| `alcy compile` | Build one source file, or standard input |
| `alcy check` | Analyze without emitting artifacts |
| `alcy test` | Build a package with its test items and run them |
| `alcy run` | Build and execute a package |
| `alcy fmt` | Reformat source files |
| `alcy lint` | Report style and design findings in source files |
| `alcy lsp` | Speak the Language Server Protocol on standard input/output |
| `alcy new` | Create a new package directory |
| `alcy init` | Create a package in an existing directory |
| `alcy clean` | Remove the build output a package or project wrote |

## Invocation basics

`alcy` reads the directory it is run in unless a positional argument
says otherwise. A positional naming an existing directory is the
package directory verbatim; an absent positional means the current
directory. `build`, `check`, and `lint` take several directories.
A command that takes a package or project never takes a bare `.al`
file as its positional - use `compile` for a single file.

A verb that needs the argument order it was given sees it as a single
string; nothing downstream re-parses it.

## `-q`, `--quiet`

Every verb except `lsp` takes `-q`/`--quiet`. It silences the narration —
the announce lines, the per-item progress, the per-test verdicts a passing
run produces, and the result line — while diagnostics, a failing
test's verdict, and anything explicitly requested (`--json`, `--list`,
`--timings`, `--diff`, `--stdout`) still print. The exit code is
unchanged.

## Channels

The toolchain never guesses where text lands, and the answer is stated
in this table:

| Text | Channel |
| --- | --- |
| Diagnostics, warnings, notes | standard error |
| The `run` announcement (`Running <path>`) | standard error |
| The result line, `--timings` output | standard output |
| The `--time-trace=PATH` document | the named path |
| The `--json` document | standard output, and nothing else |
| `lsp` protocol frames | standard input and standard output |

Color behaves per channel, not per program: redirecting one does not
change the other's styling. Text is not localized; only the
diagnostics and flag help follow `--lang`.

## Shared flags

Every verb takes these before its own arguments:

| Flag | Values | Default | Meaning |
| --- | --- | --- | --- |
| `--color` | `auto`, `always`, `never` | `auto` | Color mode for logging and diagnostics. `auto` probes the stream it writes to |
| `--lang` | `en-us` | `en-us` | Language for every message this run prints. The locale the shell exports is never consulted |
| `-t`, `--timings[=brief\|full]` | `brief`, `full` | off | Time the pipeline's phases. The phases print as a pruned tree, and `full` keeps every phase; without the flag nothing is printed |
| `--time-trace` | `PATH` | none | Write every recorded phase as a Chrome Trace Event Format document to `PATH`; exits `10` if the file cannot be written |
| `--json` | flag | off | One JSON document on standard output, for a tool reading it. Applies to `build`, `compile`, `check`, `lint`, and `test` |
| `-j`, `--jobs` | `N` | half the machine | Threads reading source files. `--jobs 0` asks for that default; `-j 1` reads in order. Everything after the read is single-threaded |
| `-C`, `--directory` | `DIR` | (none) | Change the working directory for this run; every relative path on the command line resolves against it, the way a leading `cd` would |
| `--config-dir` | `DIR` | (none) | An extra `.alcy/` directory: the `toolchain.toml`, `profile.toml`, and `lint.toml` it holds are read before the package's own and any enclosing directory's |

`--release` selects the built-in `release` profile; `--profile <name>` selects
one by name (see [the profile file](build.md#the-profile-file) in
[`build`](build.md)). The two may not be given together.

## The `--json` envelope

[Diagnostics](diagnostics.md) describes the text layout, source locations,
non-source origins, suggestions, and truncation rules shared by these reports.

A verb that accepts `--json` writes exactly one JSON object on
standard output and nothing else. Comments and notes are fields of the same
document, never interleaved with it; the timings tree is not, and neither are
trace events. `--time-trace=PATH` writes that Chrome Trace Event Format
document to `PATH`:

```json
{
  "version": 2,
  "status": "ok",
  "outcome": "built",
  "args": ["--release"],
  "output_path": "out/x86_64-unknown-linux-gnu/app",
  "link_sdk": null,
  "subject": "package app (1 target)",
  "cache": "miss",
  "configuration": null,
  "diagnostics": [],
  "stats": {
    "wall_ns": 147300000,
    "peak_memory_bytes": 480000000,
    "modules": 3,
    "functions": 120,
    "files": 3
  }
}
```

Exit codes and JSON are one contract: a tool that reads the document
ignores the exit code, a script that reads neither stays broken. Use
`--json` when you are programming against Alcy; use the exit code when
you are scripting it.

## Declared targets

A package may declare the targets it supports in `alcy.toml`:

```toml
[package]
targets = ["x86_64-unknown-linux-gnu", "aarch64-unknown-linux-gnu"]
```

The declaration constrains the builds the package accepts, what its
dependencies must support, and which configurations `alcy check
--all-targets` runs. The list has no wildcards; the known triples and
the rule in full are in the [specification](../spec/targets.md).

## Exit codes

The values are stable. Existing codes are never renumbered; a new
command gets its own value.

| Code | Name | When |
| --- | --- | --- |
| 0 | success | The command ran to completion |
| 1 | parse error / test failed | The command line was rejected, or a `test` run saw a test fail |
| 3 | build failed | `build` or `compile` could not produce its output |
| 4 | check failed / test unrunnable | `check` found errors, or the package was not a program `test` can accept |
| 5 | new failed | `new` or `init` could not create the package |
| 6 | run failed | `run` could not build or the program was not accepted |
| 7 | fmt failed | `fmt` could not read or write a file |
| 8 | fmt not clean | `fmt --check` found a file whose layout would change |
| 9 | lint failed | A denied lint finding, or `lint` could not read its input |
| 11 | clean failed | `clean` found no manifest, or an entry could not be removed |

`lsp` does not return a meaningful exit code on its happy path: it
serves until the client closes the channel.

## The package model

A package is a directory with an `alcy.toml`. A project is a directory
with an `alcy.toml` whose `[project]` table names member paths, one
name per package. Neither is required to recompile anything:
`build`/`run`/`check`/`test` read the nearest ancestor manifest,
or the positional directory you gave them.

A positional package applies to that package. A positional project applies
to every listed member: `build`, `check`, `lint`, `fmt`, and `test` walk
the members in declared order, and `test` names the member in each test
label. `run` needs an explicit choice, because a project does not say which
of its programs a reader means: add `[project] default_run` listing the
member paths to run in order. Without it, or with an empty list, `run`
stops rather than guessing.

The manifest a verb reads can be named with `--manifest <file>`: the
root stays where the run found it, and every path inside the manifest -
modules, dependencies, project members - resolves against that root, so
the same tree can be built under a manifest held anywhere else.

The trailing operand of `new` names what to create: a package name, an
owner/name pair, or (with `--project`) a project name in the same grammar.
Subdirectory paths create the directories they name; the last segment
is the package name.

## `.alcy/` directory

`.alcy/` beside the goal package's manifest holds the files that are not
the program's own description of itself. For each file the compiler
looks at the goal package first, then at an enclosing project root, then
at built-in defaults. A package-level file replaces the project's file of
the same name; the two are not merged by key. A dependency's `.alcy/`
is invisible. `--config-dir` names one more directory the compiler
reads first, whatever it is called and wherever it lives; its files
are still per-file, so one it lacks falls through to the hierarchy.

| File | Holds |
| --- | --- |
| `toolchain.toml` | Link driver and arguments, `freestanding` |
| `profile.toml` | Named build profiles and the keys that override the built-in ones |
| `lint.toml` | The linter's levels, options, and `borrow-checks` |

The key grammar inside each file is on the page of the command that
reads it: [`build`](build.md), [`lint`](lint.md).

## Configuration and environment

Where a build setting comes from is part of the command's contract:

- Build settings come from the command line or the project's files.
  `--lang` chooses the message language and `NO_COLOR` only turns color
  off; neither changes an artifact. One known exception remains: a
  native executable's link resolves the host's C runtime and SDK,
  which are discovered from the host installation and its platform
  SDK environment variables. Only that artifact is not reproducible
  across machines. Objects, assembly, IR, and wasm modules do not link
  and are; the host path a native link resolved is reported as
  `link_sdk` in `--json` - an SDK or kit directory on macOS and
  Windows, the startup-file directory on Linux.
- `compile` reads no configuration file. It never consults `alcy.toml`
  or `.alcy/`, so one command line is the whole story. Its profile and
  toolchain choices are built in or given as flags.
- `build` reads the goal package's `alcy.toml`, which declares what is
  built, and its `.alcy/` files, which say how. A flag overrides any
  key in a `.alcy/` profile or toolchain file. A dependency's `.alcy/`
  is never read.
- The two commands accept the same build and emission flags, including
  `--emit`, `--backend`, and `--freestanding`. `compile`'s `--stdin`,
  `--no-std`, and `--deps` exist because its input has no package;
  a package states those choices in its manifest.

## Where things live

- `docs/spec/` - the normative language. Rules a program can observe.
- `docs/guide/` - reading order for humans new to Alcy.
- `docs/tools/` - this page: the command line itself.
- `src/docs/` - how the compiler is put together.

## See also

- [Backends and output formats](backends.md)
- [The getting-started guide](../guide/en/02-getting-started.md)
- `alcy --help` on your machine - the authoritative synopsis for the build you
  have
