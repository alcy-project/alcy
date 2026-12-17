# Benchmarks

Two runners, kept apart because they measure different things.

- The **process runner** times the real `alcy` binary as a process, so
  it includes startup, argument parsing, the filesystem, the linker,
  and process overhead. This is what a user waits for.
- The **microbenchmark engine** (`src/benchmarks`) times a compiler
  phase in process, so none of the above is in the number and a phase
  can be compared on its own.
- The **program runner** (`tools/bench_program.py`) times the binary a
  fixture builds, not the compiler that built it. The build happens once
  per run, before any repetition, and is never part of a sample.

The first two are driven from `tools/bench_compiler.py`,
compared with `tools/bench_compare.py`:

    uv run ./tools/bench_compiler.py process      # the real binary
    uv run ./tools/bench_compiler.py micro        # phases, in process
    uv run ./tools/bench_compare.py a.jsonl b.jsonl
    uv run ./tools/bench_compiler.py reconcile

All of them write the same result schema, so a comparison reads the
same either way. What differs is the fixture lifecycle and what the
number includes. `kind` tells them apart and a comparison selects
records by `benchmark_id`, so they are never lined up against each
other.

An `lsp-session` case (`kind = "compiler-lsp-session"`, with `phase` one of
`open`, `edit`, `hover`) drives the real server over a manifest
package: one session per repetition, timed from inside - from the
phase's request being written to its answer arriving. The spawn and
the session setup before the phase are setup, not the number, and the
figure carries the manifest, the siblings, and the transport that the
in-process lsp cases leave out.

## Program cases

A program case is declared in `benchmarks/suites/program.toml`. It
builds the fixture with the `build` argv (never timed), then times the
`run` argv - always the binary the build just wrote, inside the scratch
copy of the fixture. The program's stdout is checked against
`expected_stdout` and its exit code against `expected_exit` on every
run, so a number from a binary that stopped doing the work is a
failure, not a sample.

    uv run ./tools/bench_program.py run --cases program/sort-vec-10k
    uv run ./tools/bench_program.py smoke

The records are `kind = "program"` and carry the `build` argv alongside
the `run` argv they measure; the comparison treats `build` as part of
the work, so a binary built differently is not lined up against one
built the old way.

## Process cases

A case is declared in `benchmarks/suites/compiler.toml` and runs a
fixture directory under `benchmarks/fixtures/`. The command is an
argument vector, never a shell string, and the runner accepts no
arbitrary flags beyond the ones the case declares.

    uv run ./tools/bench_compiler.py process --build-subdir build_release
    uv run ./tools/bench_compiler.py process --cases compiler/compile-executable
    uv run ./tools/bench_compiler.py micro --output out/bench.jsonl
    uv run ./tools/bench_compare.py before.jsonl after.jsonl
    uv run ./tools/bench_compiler.py reconcile --build-subdir build_release

Results are JSONL, one object per case, and the raw samples are always
kept: an aggregate without its samples cannot be checked against a
re-run, and a percentile is a claim about a distribution rather than a
measurement. A schema version travels with every record, so a later
change to the format is detectable rather than silent.

Numbers are only comparable within one host, one build configuration,
and one fixture digest. The runner records all three; the comparison
refuses to compare records that disagree on them rather than averaging
across them. A debug build's figures describe that build rather than
the compiler, so `build_mode` travels with the record too.

`compiler/compile-executable` and `compiler/compile-executable-unoptimized` are
the same work at two optimization levels. Reading their two lines off one run is
what measures what `--release` bought; the comparison subcommand is for a before
and an after of the *same* case.

## What the engine measures, and what it does not

The engine reports the *steady-state* cost of a phase: the same bytes,
run again and until the machine is warm. A `--time-trace` run is one
invocation, and the phases that touch the file pay its first touch once,
along with staging the standard library. The two are not expected to
agree — for a small file the difference is several times over — and
closing that gap would mean measuring something less useful. `reconcile`
prints them side by side so the difference is visible rather than
assumed, and judges the one thing it can: that the engine reproduces its
own figures across two runs, which is what catches a broken clock, a
missing warmup, or a batch that swallowed the work.

Neither judgement is CI's to make. A shared runner is not a quiet
machine — the same case measured twice on one moved by thirty percent,
against one or two on a quiet machine — so a check on it would be a coin
flip that blocks merges and teaches everyone to re-run. CI runs `smoke`
instead, which judges the shape of the result and not its speed:

    uv run ./tools/bench_compiler.py smoke

Every case present, every sample counted, a clock named, a figure above
zero, a generated source the compiler still accepts, and every process
case's own command runs once with the exit the suite expects. A noisy machine
cannot make any of those false. `reconcile` needs a release build and
refuses a debug one, whose figures describe that build rather than the
compiler.

A wall time says how long a case took, not where it went. The compiler's
own `--time-trace` breaks a build down: `emit-object`, `lld-startup`
(the embedded linker's one-time probe of the host's startup files), and
`lld-link` are separate rows, so a link's cost reads apart from the
front end's:

    alcy build . -o out/app --time-trace
