# `alcy run`

Build the package and execute it. `alcy run` does everything
`alcy build` does to reach a linked program, `exec`s it, and lets its
exit status stand.

## Usage

```console
$ alcy run [--release | --profile <NAME>] [--linker DRIVER] [--link-args ARG]...
         [--on-panic abort|backtrace] [--optimize on|off] [--overflow-checks on|off]
         [--target TRIPLE] [--no-cache] [--freestanding]
         [PACKAGE-DIR] [-- ARGS...]
```

`PACKAGE-DIR` defaults to the current directory. A positional ending
in `.al` is rejected; `compile` is the command for one file.

## The program arguments

Everything after `--` is the program's argument list, in order, as
written. Nothing before it is treated as the program's own operand,
so `alcy run -- arg1 arg2` passes `arg1` and `arg2` and never as the
package's directory.

## What it runs

`alcy run` announces the program being run on standard error:

```console
$ alcy run
Building  package hello (1 target)
Built     out/hello (1.20 s, cache miss)
Running   out/hello
```

The `Built ...` and `Running ...` lines go to standard error before the
program starts, so a pipeline parses the program's own standard output
cleanly. The build line reports the build alone; the command's exit code
is the program's.

A suite runs the members named by `[suite] default_run`, in declared
order. Without that key, or with an empty list, `alcy run` stops with an
error rather than guessing which programs you meant. Explicit member
paths still run one program each.

`--allow-unsupported-targets` downgrades the `targets` declaration
contract to a warning: the package, or a dependency of it, does not
list the target being built for, and the run goes ahead anyway.
See [the target contract](../spec/targets.md) for what the declaration
means.

## Builds the run keeps

| Mode | Behavior |
| --- | --- |
| package with an entry | built, then `exec`ed |
| library-only package | no entry, so the run fails without an artifact to point at |
| suite with `default_run` | each listed member's program runs in order |
| suite without `default_run` | refused: no program was named |

## Panics

| Profile/flag | What a panic does |
| --- | --- |
| `abort` (default) | Writes the panic line and aborts |
| `backtrace` | Also walks the frame chain and names the frames it can see |

```console
$ alcy run --on-panic backtrace
Running   panic
panic at main.al:7:5: boom
  at inner (main.al:7:5)
  at main (main.al:2:7)
```

`--on-panic` overrides the profile's `on-panic` key.

## Running a wasm module

`alcy run --target=wasm32-unknown-emscripten` runs the module through
`node` or `bun`, whichever is on `PATH`. A temporary WASI host shim is
written for the run, so no Node project is needed; the module's
arguments follow `--` as usual. The module's exit status becomes the
run's exit status. With neither interpreter on `PATH`, the run is
refused before building.

## Exit codes

| Code | Meaning |
| --- | --- |
| 0 | the program exited with `0`. The exit code of the program itself is at the shell, not here |
| 6 | the package was not a program `alcy run` can launch (build error, missing entry, a suite, a library) |
| the program's own exit code | otherwise; for a suite, the first failing program's code |

For a suite, the runs continue after a failing program. A line on standard
error says how many programs ran and how many failed.

## See also

- [`alcy build`](build.md) - the artifact without running it
- [`alcy check`](check.md) - analyze without emitting
- `alcy run --help` - the synopsis for this build
