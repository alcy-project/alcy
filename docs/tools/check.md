# `alcy check`

Analyze a package or project and stop before writing any artifact.
`check` runs the whole frontend - parse, resolve, type-check, drop
elaboration, borrow check - and reports what it finds. It is the
command you run in your editor's save hook and the one a CI check
step calls; it never produces an object file and never touches the
linker.

## Usage

```console
alcy check [--target TRIPLE]... [--all-targets] [--manifest FILE]
           [--mod MODULE]... [DIR]...
```

Each `DIR` names a package or a project (default: the current
directory). Several directories may be named; each is checked in turn.
A `.al`-suffixed positional is rejected - `check` reads a package, not
a single file.

## Targets

| Form | Meaning |
| --- | --- |
| `alcy check` | The package or project in the current directory |
| `alcy check path/to/pkg` | The package or project at the given path |
| `alcy check pkg-a pkg-b` | Each named package or project, in order |

`--mod MODULE` narrows the report to the named modules (repeatable,
`[modules]` spelling). The analysis itself still covers the whole
package, which is what resolution needs; the scope keeps the named
modules and everything nested under them. `--mod` applies to one
root.

## Configurations

`check` analyses one target configuration per invocation by default:
the host triple. Two flags widen that:

| Flag | Meaning |
| --- | --- |
| `--target <triple>` | Check the given target instead of the host. Repeatable; each triple is checked in turn. |
| `--all-targets` | Check every target the package declares in `[package] targets`, or, if none, the toolchain's default set. |
| `--target` with `--all-targets` | Checked in addition to the set `--all-targets` selects; the named targets are checked first. |
| `--allow-unsupported-targets` | Downgrade the "dependency does not declare support" error to a warning and still run the checks. See `alcy.toml` and [targets.md](../spec/targets.md) for the contract. |
| `--manifest <file>` | Read the goal package's manifest from this file; the root stays where the run found it, and paths in the manifest resolve against it (see [build](build.md)). |

The descriptor `#[when]` reads is exactly the one the named triple
carries; `testing` is always false under `check`, and `freestanding`
comes from the goal package's `.alcy/toolchain.toml`. The run opens
with a `Checking` line naming the package, project, or file, and closes
each configuration with a line naming its triple and its time --
`FAILED` appended when it failed -- followed by its own diagnostics.
With several configurations the run checks every one of them, in the
order the manifest (or the command line) names them, even when one
fails, and one `Summary` line closes the run and names the
configurations that failed. With one configuration the same three
lines print, without the configuration count on the first.

Exit code is 4 if any configuration found an error, else 0. In
`--json` mode with several configurations the document carries a
`configurations` array with one entry per checked target; see below.

## What it verifies

- The lexer and parser produce a well-formed tree.
- Name resolution binds every path.
- Type checking infers and checks every body.
- Drop elaboration and the borrow check pass over every lowered function.
- Items under `#[when(testing)]` are left out of a `check`: they exist
  only for a test run.

A package with an error the language rules do not allow cannot slip
past `check`; it reports everything in one run, in the order analysis
reaches it, and its exit code is the gate.

## Examples

```console
$ alcy check
Checking  package hello
x86_64-unknown-linux-gnu (3.46 ms)
Summary   1 check passed  (1 file, 1 module, 1 function, debug profile, 3.46 ms, 71.8 MiB peak)
$ alcy check --json
{"version":2,"command":"check","status":"ok","outcome":"checked","cache":"off","configuration":{"target":"host","backend":"direct","output_kind":"executable","profile":"debug","linker":null,"output":null},"summary":"Summary   1 check passed  (1 file, 1 module, 1 function, debug profile, 2.92 ms, 71.7 MiB peak)","output_path":null,"subject":"1 check passed","stats":{"files":1,"modules":1,"functions":1,"findings":0,"fixes":0,"tests":0,"test_failures":0,"test_ended_early":false,"output_bytes":0,"wall_ns":2916373,"peak_memory_bytes":75165696},"diagnostics":[]}
```

Diagnostics of the form `error[ECxxx]`/`warning[WCxxx]` are the same
spans and codes `build` would report; the span format is
`--> file:offset+length` with the snippet beside it. The diagnostic
codes are named by the stage that emitted them, not by a stable
document index - the document you are reading now is the reference.

With several configurations, the JSON document carries a
`configurations` array instead of the single-run fields: one element
per checked target, each with `target`, `status`, `outcome`, `stats`
(`files`, `modules`, `functions`) and its own `diagnostics`. The
top-level `diagnostics` is not emitted in that mode, and there is no
top-level `summary`; the array is the whole report. A single
configuration keeps the document a previous release printed: top-level
`diagnostics`, `summary`, `cache` and `stats` as usual.

## Exit codes

| Code | Meaning |
| --- | --- |
| 0 | success |
| 4 | the analysis found an error, in at least one configuration |

## See also

- [`alcy build`](build.md) - emit an artifact
- [`alcy lint`](lint.md) - warnings and style the compiler does not enforce
- `alcy check --help` - the synopsis for this build
