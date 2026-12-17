# Benchmarks

Three domains, three runners, one record format. They are kept apart
because they measure different things, and alcy answers a different
question in each:

| Domain | What the number is | Declared in | Driven by | Record `kind` |
| --- | --- | --- | --- | --- |
| compiler, as a process | wall time of the `alcy` binary: startup, argument parsing, the filesystem, the linker | `benchmarks/suites/compiler.toml` | `tools/bench_compiler.py process` | `compiler-process` |
| compiler, in process | one compiler phase, no process boundary, no file in the way | the engine, not a suite file | `tools/bench_compiler.py micro` | `compiler-micro` |
| compiler, as a session | one editor-session phase, timed from inside the session | `benchmarks/suites/compiler.toml` | `tools/bench_compiler.py process` | `compiler-lsp-session` |
| generated program | execution time of the binary a fixture builds | `benchmarks/suites/program.toml` | `tools/bench_program.py run` | `program` |

`compiler` names the alcy binary as a whole - the compiler and the
subcommands that ride in the same binary (`fmt`, `lint`, `lsp`) - not
the compiler passes in particular. `program` names the binary alcy
produced, not the compiler that produced it. The kinds are prefixed so
a record is self-describing wherever it travels; the comparison selects
records by `benchmark_id` and never lines two domains up against each
other.

The policy, here and in `src/docs/performance.md`: measurement is split
into the three domains; CI never gates on a number, only on the shape
of a run; and the program suite is the acceptance gate for generated
code - an optimization of the emitter is accepted on the program
suite's figures, not on the compiler's own. If you change code that
alcy emits, run the program suite before and after. If you change the
compiler, run the compiler suite. Figures are reported, not gated: a
shared runner is not a quiet machine, and a check that blocks a merge
on a noisy clock teaches everyone to re-run instead of to optimize.

The compiler suite is driven from `tools/bench_compiler.py`, the
program suite from `tools/bench_program.py`; both compare through
`tools/bench_compare.py`:

    uv run ./tools/bench_compiler.py process      # the real binary
    uv run ./tools/bench_compiler.py micro        # phases, in process
    uv run ./tools/bench_program.py run           # the generated binary
    uv run ./tools/bench_compare.py a.jsonl b.jsonl
    uv run ./tools/bench_compiler.py reconcile

All of them write the same result schema, so a comparison reads the
same either way. What differs is the fixture lifecycle and what the
number includes.

An `lsp-session` case (`kind = "compiler-lsp-session"`, with `phase`
one of `open`, `edit`, `hover`) drives the real server over a manifest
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

The records are `kind = "program"`:

    {
      "schema_version": 1,
      "benchmark_id": "program/sort-vec-10k",
      "kind": "program",
      "command": ["out/app"],              // the timed argv
      "build": ["build", ".", "-o", "out/app", "--release"],
      "binary_bytes": 11720,               // the generated binary
      "fixture_digest": "3110d95877edefe2",
      "target": "linux-x86_64",
      "build_subdir": "build",
      "build_mode": "debug",               // the alcy build that produced the binary
      "repetitions": 25, "warmup": 5,
      "samples_ns": [...], "stats": {...}  // count, min, p50, mean, max, stddev
    }

`command` is the timed argv and `build` the build argv; `binary_bytes`
is the generated binary's size, not the compiler's. A comparison lines
two program records up only when `benchmark_id`, `fixture_digest`,
`command`, `build`, `target`, `build_subdir`, and `build_mode` all
agree, so a binary built with different flags is never read as a before
and after of one built the old way. (`kind` is deliberately not a
comparison key: it names which runner wrote the record, not which work
was measured, and `benchmark_id` already names the work.)

The `sort-vec-10k` fixture generates its 10,000 `i64`s in memory
(splitmix64, fixed seed), sorts them, and prints one fold over the
sorted sequence; the expected stdout in the suite pins the fold, so a
wrong sort or a changed generator fails the run instead of producing a
number. Nothing in a program run reads the filesystem beyond the
fixture itself.

Two deliberate limits. The `exe-*` end-to-end cases are correctness
oracles and are never timed, and neither are the program cases a place
to hide a correctness check's cost. And there is no wasm program case
yet: timing the generated wasm means picking a runtime (wasmtime or
bun) and a clock inside it, which is a decision of its own; until then
the wasm output is checked, not benchmarked.

## Compiler cases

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
what measures what `--release` bought; the comparison is for a before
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

## What CI gates, and what it does not

Neither judgement is CI's to make. A shared runner is not a quiet
machine — the same case measured twice on one moved by thirty percent,
against one or two on a quiet machine — so a check on it would be a coin
flip that blocks merges and teaches everyone to re-run. CI runs the two
smokes, which judge the shape of a run and not its speed:

    uv run ./tools/bench_compiler.py smoke
    uv run ./tools/bench_program.py smoke

One line each: the compiler smoke checks that the engine produced a full,
well-formed result (every case present, every sample counted, a clock
named, a figure above zero, the generated source still accepted, and
every compiler case's own command runs once with the exit the suite
expects); the program smoke builds each fixture once and runs it once,
requiring the exit code and stdout the suite declares. A noisy machine
cannot make either false. `reconcile` needs a release build and refuses
a debug one, whose figures describe that build rather than the compiler.

A wall time says how long a case took, not where it went. The compiler's
own `--time-trace` breaks a build down: `emit-object`, `lld-startup`
(the embedded linker's one-time probe of the host's startup files), and
`lld-link` are separate rows, so a link's cost reads apart from the
front end's:

    alcy build . -o out/app --time-trace

## Which one to run for your change

- A change to the *generated code* (lowering, codegen, the optimizer,
  the standard library's emitted paths): `bench_program.py run` before
  and after, compared with `bench_compare.py`. This is the acceptance
  gate; a program-suite delta is the number that says whether the
  change did anything.
- A change to the *compiler itself* (frontend, analyzer, borrow check,
  CLI): `perf_compiler.py` for instructions and `bench_compiler.py
  process` / `micro` for wall time, before and after, compared the same
  way. `src/docs/performance.md` is the loop they are steps in.
- A change to *both* (the common case): report both. A faster compiler
  that emits slower code is a loss, and the two suites see different
  halves of it.
- Neither suite gates a merge. They exist so that "it is faster" is a
  measurement, and CI's smokes exist so that the harness does not rot.
