#!/usr/bin/env python3

# Copyright 2026 The Alcy Project Authors
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""Benchmarks over the alcy compiler itself.

Times `alcy` as a process, so a number here includes startup, argument
parsing, the filesystem, and the linker. That is what a user waits for,
which is the reason this runner is separate from the in-process
microbenchmark engine: the two answer different questions and their
numbers must not be averaged together.

Cases are declared in benchmarks/suites/compiler.toml and run a fixture
directory under benchmarks/fixtures/. The command is an argument vector,
never a shell string.

Results are written as JSONL, one record per case, keeping the raw
samples: an aggregate whose samples were discarded cannot be checked
against a re-run. Compare two files with `tools/bench_compare.py`.

    uv run ./tools/bench_compiler.py process --cases compiler/compile-executable
    uv run ./tools/bench_compiler.py micro
    uv run ./tools/bench_compiler.py smoke
"""

import argparse
import json
import shutil
import subprocess
import sys
import tempfile
import tomllib
from pathlib import Path

from bench_common import (
    SCHEMA_VERSION,
    SuiteError,
    append_jsonl,
    check_records_shape,
    environment,
    fixture_digest,
    infer_build_mode,
    load_jsonl,
    prepare_workspace,
    resolve_out_file,
    run_once,
    summarize,
)
from utils import fresh, log, timing
from utils.paths import project_root_dir


def load_suite(path: Path) -> list[dict]:
    with open(path, "rb") as f:
        data = tomllib.load(f)
    version = data.get("schema_version")
    if version != SCHEMA_VERSION:
        raise SuiteError(f"{path}: schema_version {version!r} is not {SCHEMA_VERSION}")
    cases = data.get("case")
    if not isinstance(cases, list) or not cases:
        raise SuiteError(f"{path}: no cases declared")
    for case in cases:
        for key in ("id", "fixture", "argv", "expected_exit"):
            if key not in case:
                raise SuiteError(f"{path}: case is missing {key!r}: {case}")
        if not isinstance(case["argv"], list) or not all(
            isinstance(a, str) for a in case["argv"]
        ):
            raise SuiteError(f"{path}: {case['id']}: argv must be a list of strings")
        kind = case.get("kind", "compiler-process")
        if kind not in ("compiler-process", "compiler-lsp-session"):
            raise SuiteError(f"{path}: {case['id']}: unknown kind {kind!r}")
        if kind == "compiler-lsp-session" and case.get("phase") not in (
            "open",
            "edit",
            "hover",
        ):
            raise SuiteError(
                f"{path}: {case['id']}: a compiler-lsp-session case needs a phase"
            )
    return cases


def measure_lsp_session(
    case: dict,
    binary: Path,
    fixtures_dir: Path,
    build_subdir: str,
    build_mode: str,
) -> dict:
    """One editor session per repetition, timed from inside the session.

    The driver spawns the real server, speaks the protocol, and reports
    the nanoseconds one phase took: the process spawn and the setup
    before the phase are setup, not the number. The suite's repetitions
    pool the per-session figures into the record the other kinds write.
    """
    repetitions = int(case.get("repetitions", 10))
    warmup = int(case.get("warmup", 2))
    driver = project_root_dir / "tools" / "lsp_session_driver.py"

    with tempfile.TemporaryDirectory(prefix="alcy_bench_") as scratch:
        work_dir = Path(scratch)
        digest = fixture_digest(fixtures_dir / case["fixture"])
        cwd = prepare_workspace(case, fixtures_dir, work_dir)
        argv = [
            sys.executable,
            str(driver),
            "--alcy",
            str(binary),
            "--root",
            str(cwd),
            "--phase",
            case["phase"],
        ]
        samples_ns: list[int] = []
        for _ in range(warmup + repetitions):
            proc = subprocess.run(
                argv, cwd=cwd, capture_output=True, text=True, timeout=300
            )
            if proc.returncode != case["expected_exit"]:
                raise SuiteError(
                    f"{case['id']}: exit {proc.returncode}, "
                    f"want {case['expected_exit']}: {proc.stderr.strip()}"
                )
            if _ >= warmup:
                samples_ns.append(json.loads(proc.stdout)["ns"])

    record = {
        "schema_version": SCHEMA_VERSION,
        "benchmark_id": case["id"],
        "kind": "compiler-lsp-session",
        "command": ["alcy", "lsp", "--phase", case["phase"]],
        "fixture_digest": digest,
        "repetitions": repetitions,
        "warmup": warmup,
        "samples_ns": samples_ns,
        "stats": summarize(samples_ns),
    }
    record.update(environment(binary, build_subdir, build_mode))
    return record


def measure(
    case: dict,
    binary: Path,
    fixtures_dir: Path,
    build_subdir: str,
    build_mode: str,
) -> dict:
    argv = [str(binary), *case["argv"]]
    repetitions = int(case.get("repetitions", 10))
    warmup = int(case.get("warmup", 2))

    with tempfile.TemporaryDirectory(prefix="alcy_bench_") as scratch:
        work_dir = Path(scratch)
        # The digest is of the checked-in fixture, not of the scratch copy:
        # it identifies the input, and the copy is byte-identical to it.
        digest = fixture_digest(fixtures_dir / case["fixture"])
        cwd = prepare_workspace(case, fixtures_dir, work_dir)

        for _ in range(warmup):
            run_once(argv, cwd)

        samples_ns: list[int] = []
        for _ in range(repetitions):
            elapsed, code = run_once(argv, cwd)
            if code != case["expected_exit"]:
                raise SuiteError(
                    f"{case['id']}: exit {code}, want {case['expected_exit']}"
                )
            samples_ns.append(elapsed)

    record = {
        "schema_version": SCHEMA_VERSION,
        "benchmark_id": case["id"],
        "kind": "compiler-process",
        # The arguments, not the path of the binary that ran them: two
        # builds of the same tree differ in that path, and comparing
        # them is the point.
        "command": list(case["argv"]),
        "fixture_digest": digest,
        "repetitions": repetitions,
        "warmup": warmup,
        "samples_ns": samples_ns,
        "stats": summarize(samples_ns),
    }
    record.update(environment(binary, build_subdir, build_mode))
    return record


# The microbenchmark driver, a separate binary: it links the compiler as
# a library and never the cli, so what it times has no process boundary
# and no argument parsing in it.


def print_micro(record: dict) -> None:
    stats = record["stats"]
    print(
        f"{record['benchmark_id']}: p50 {stats['p50'] / 1e6:.3f}ms "
        f"p95 {stats['p95'] / 1e6:.3f}ms over {stats['count']} samples"
        f"{'' if record['confidence'] == 'ok' else ' (low confidence)'}"
    )


def run_micro(
    build_subdir: str, build_mode: str, output: str, cases: str, no_build: bool
) -> int:
    """Runs the engine over the cases it was compiled with.

    There is no suite file to read: a case is added to the driver, not to
    a manifest, because a micro case is a call into a module rather than
    a command line. The filter narrows a run without a rebuild.
    """
    try:
        driver = resolve_out_file(build_subdir, "benchmarks", no_build=no_build)
    except SuiteError as e:
        print(f"error: {e}")
        return -1

    target = Path(output) if output else None
    argv = [str(driver), "--build-subdir", build_subdir, "--build-mode", build_mode]
    if cases:
        argv += ["--cases", cases]
    # The source is written out so a `check` run can be pointed at the
    # very input these figures came from, which is what the reconcile
    # step needs on both sides.
    if target is not None:
        argv += ["--emit-source", str(target.with_suffix(".al"))]
    proc = subprocess.run(argv, capture_output=True, text=True, encoding="utf-8")
    if proc.returncode != 0:
        print(proc.stdout)
        print(proc.stderr, file=sys.stderr)
        return -1

    records = [json.loads(line) for line in proc.stdout.splitlines() if line]
    if not records:
        print("error: the driver reported no cases")
        return -1
    if target is not None:
        append_jsonl(target, records)
    for record in records:
        print_micro(record)
    if target is not None:
        print(f"wrote {len(records)} record(s) to {target}")
    return 0


# How far two runs of the same case may differ before the harness itself
# is suspect. A shared CI runner is noisy, so the band is wide; it exists
# to catch a broken clock, a missing warmup, or a batch that swallowed the
# work, not to measure the machine.
REPRODUCIBILITY_TOLERANCE = 0.25

# The width the engine runs at when nothing says otherwise. Large enough
# that a sample is far longer than the clock's own cost.
DEFAULT_WIDTH = 64


def phase_totals(trace_path: Path) -> dict[str, float]:
    """Each phase's total, in microseconds, as a Chromium trace records it.

    A trace event's `dur` is microseconds because that is the unit the
    format defines; the engine counts nanoseconds and is converted where
    the two meet, rather than either side being changed, so that the trace
    document stays pasteable into a viewer.
    """
    try:
        document = json.loads(trace_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as e:
        raise SuiteError(f"cannot read {trace_path}: {e}") from e
    totals: dict[str, float] = {}
    for event in document.get("traceEvents", []):
        totals[event["name"]] = totals.get(event["name"], 0.0) + event["dur"]
    return totals


def engine_run(
    driver: Path,
    build_subdir: str,
    build_mode: str,
    width: int,
    record_path: Path,
    source_path: Path,
) -> dict[str, dict]:
    """Runs the engine once and returns its cases by name."""
    done = subprocess.run(
        [
            str(driver),
            "--build-subdir",
            build_subdir,
            "--build-mode",
            build_mode,
            "--functions",
            str(width),
            "--output",
            str(record_path),
            "--emit-source",
            str(source_path),
        ],
        capture_output=True,
        text=True,
        encoding="utf-8",
    )
    if done.returncode != 0:
        raise SuiteError(f"the engine failed: {done.stderr.strip()}")
    return {
        r["name"]: r for r in load_jsonl(record_path) if r["kind"] == "compiler-micro"
    }


def run_smoke(build_subdir: str, verbose: bool = False, no_build: bool = False) -> int:
    """Checks that the engine produced a full, well-formed result.

    This is the part of checking the harness that survives a machine
    nobody controls. It says nothing about how fast anything was: it
    looks at the shape of what came out, so a case that stopped being
    measured, a clock that read zero, a policy that collected nothing, or
    a generator that stopped producing a program the compiler accepts,
    all fail. A runner being noisy cannot make any of those true, and
    they cannot be told apart by a figure that is allowed to be wrong.

    The one judgement it makes is about the generated source, which is
    exact: the compiler has to accept it. A case measuring error
    recovery would otherwise look like a case measuring a parser. Each
    process case's own command runs once, with the exit the suite
    expects, because a fixture that stopped building is a case
    measuring nothing and no shape check can see it.
    """
    try:
        driver = resolve_out_file(build_subdir, "benchmarks", no_build=no_build)
        binary = resolve_out_file(build_subdir, "alcy", no_build=no_build)
    except SuiteError as e:
        print(f"error: {e}")
        return -1

    with tempfile.TemporaryDirectory(prefix="alcy_smoke_") as scratch:
        work = Path(scratch)
        record_path = work / "smoke.jsonl"
        source_path = work / "bench.al"
        done = subprocess.run(
            [
                str(driver),
                "--build-subdir",
                build_subdir,
                "--functions",
                str(DEFAULT_WIDTH),
                "--output",
                str(record_path),
                "--emit-source",
                str(source_path),
            ],
            capture_output=True,
            text=True,
            encoding="utf-8",
        )
        if done.returncode != 0:
            print(done.stderr, file=sys.stderr)
            return -1

        records = load_jsonl(record_path)
        if not records:
            print("error: the engine wrote no record")
            return -1

        problems = check_records_shape(
            records, kinds={"compiler-micro"}, require_clock=True
        )
        seen = set()
        for record in records:
            name = record["benchmark_id"]
            seen.add(name)
            stats = record.get("stats", {})
            samples = record.get("samples_ns", [])
            # Reported rather than required: how many samples a policy
            # gathers depends on how fast the host is, and a slow runner
            # is not a broken case.
            if verbose:
                print(
                    f"       {name}: p50 {stats.get('p50', 0) / 1e6:.3f}ms over "
                    f"{len(samples)} samples, {record.get('confidence')} "
                    f"confidence"
                )

        # The checked-in suite, because smoke is the shape check the
        # check runs rather than a driver for another suite.
        suite = load_suite(project_root_dir / "benchmarks/suites/compiler.toml")
        fixtures = project_root_dir / "benchmarks/fixtures"
        for case in suite:
            case_argv = [str(binary), *case["argv"]]
            cwd = prepare_workspace(case, fixtures, work / "compiler")
            _, code = run_once(case_argv, cwd)
            if code != case["expected_exit"]:
                problems.append(
                    f"{case['id']}: exit {code}, want {case['expected_exit']}"
                )

        probe = work / "probe"
        probe.mkdir()
        shutil.copyfile(source_path, probe / "main.al")
        (probe / "alcy.toml").write_text(
            '[package]\nname = "probe"\nversion = "0.1.0"\nlicense = ""\n\n'
            '[modules]\ninclude = ["main"]\n\n'
            '[dependencies]\n"alcy/std/*" = {}\n\n'
            '[[bin]]\nname = "probe"\npath = "main.al"\n',
            encoding="utf-8",
        )
        accepted = subprocess.run(
            [str(binary), "check", ".", "--json"],
            capture_output=True,
            text=True,
            encoding="utf-8",
            cwd=probe,
        )
        try:
            verdict = json.loads(accepted.stdout)
        except json.JSONDecodeError:
            problems.append("the compiler's verdict was not JSON")
        else:
            if verdict.get("status") != "ok" or verdict.get("diagnostics"):
                problems.append(
                    "the generated source does not compile: "
                    f"{verdict.get('diagnostics')}"
                )

    if problems:
        for problem in problems:
            print(f"BAD    {problem}")
        return 1
    print(
        f"ok     {len(seen)} micro case(s) reported, {len(suite)} compiler "
        f"case(s) ran, and the fixture compiles"
    )
    return 0


def run_reconcile(
    build_subdir: str, build_mode: str, tolerance: float, no_build: bool
) -> int:
    """Checks that the engine measures what it claims, and shows the rest.

    Two things are worth knowing and only one of them can be a requirement.

    The engine's figure is the *steady-state* cost of a phase: the same
    bytes, run again and again, warm. A `--time-trace` run is a single
    invocation, and the phases that touch the file pay its first touch
    once. The two are therefore not expected to agree, and are not
    compared as though they should: for a small file the difference is an
    order of magnitude, and closing it would mean making the engine
    measure something less useful. They are printed side by side, so the
    gap is visible rather than assumed.

    What can be required is the harness itself. Run twice on one machine and
    a case's median should land in the same place; if it does not, the
    clock, the warmup, or the batching is wrong, and every number the
    engine ever produced is suspect. That is the check CI runs.
    """
    try:
        driver = resolve_out_file(build_subdir, "benchmarks", no_build=no_build)
        binary = resolve_out_file(build_subdir, "alcy", no_build=no_build)
    except SuiteError as e:
        print(f"error: {e}")
        return -1

    if build_mode != "release":
        # A debug build carries assertions and sanitizers, so its timings
        # describe that build rather than the compiler. Refused rather
        # than warned about: the spread below would be read as a verdict
        # on the harness when it is really a verdict on the build.
        print(
            f"error: reconcile needs a release build; out/{build_subdir} is "
            f"{build_mode!r}"
        )
        print("       a debug build's figures are not a measurement of the compiler")
        return -1

    with tempfile.TemporaryDirectory(prefix="alcy_reconcile_") as scratch:
        work = Path(scratch)
        source_path = work / "bench.al"
        try:
            first = engine_run(
                driver,
                build_subdir,
                build_mode,
                DEFAULT_WIDTH,
                work / "first.jsonl",
                source_path,
            )
            second = engine_run(
                driver,
                build_subdir,
                build_mode,
                DEFAULT_WIDTH,
                work / "second.jsonl",
                source_path,
            )
        except SuiteError as e:
            print(f"error: {e}")
            return -1

        trace_path = work / "trace.json"
        probe2 = work / "probe-trace"
        probe2.mkdir()
        shutil.copyfile(source_path, probe2 / "main.al")
        (probe2 / "alcy.toml").write_text(
            '[package]\nname = "probe"\nversion = "0.1.0"\nlicense = ""\n\n'
            '[modules]\ninclude = ["main"]\n\n'
            '[dependencies]\n"alcy/std/*" = {}\n\n'
            '[[bin]]\nname = "probe"\npath = "main.al"\n',
            encoding="utf-8",
        )
        check = subprocess.run(
            [
                str(binary),
                "check",
                ".",
                "--time-trace",
                str(trace_path),
            ],
            capture_output=True,
            text=True,
            encoding="utf-8",
            cwd=probe2,
        )
        if check.returncode != 0:
            detail = check.stderr.strip() or check.stdout.strip()
            print(f"error: {binary} refused {source_path}: {detail[:400]}")
            return -1
        try:
            traces = phase_totals(trace_path)
        except SuiteError as e:
            print(f"error: {e}")
            return -1

        print(f"engine, two runs at {DEFAULT_WIDTH} functions:")
        failures = 0
        rows = 0
        for name in sorted(set(first) & set(second)):
            one = first[name]["stats"]["p50"]
            two = second[name]["stats"]["p50"]
            smaller = min(one, two)
            spread = abs(one - two) / smaller if smaller > 0 else 0.0
            unstable = spread > tolerance
            if unstable:
                failures += 1
            rows += 1
            print(
                f"  {'BAD' if unstable else 'ok':4} {name}: "
                f"{one / 1000.0:.3f}ms then {two / 1000.0:.3f}ms "
                f"({spread * 100:.1f}% apart)"
            )

        print()
        print("against one compiler run, for scale rather than for agreement:")
        for name in sorted(set(first) & set(traces)):
            engine_us = first[name]["stats"]["p50"] / 1000.0
            traced_us = traces[name]
            if min(engine_us, traced_us) <= 0:
                continue
            print(
                f"       {name}: engine {engine_us:.3f}ms steady-state, "
                f"trace {traced_us:.3f}ms for the whole invocation"
            )

    if not rows:
        print("reconcile: the engine reported no case twice")
        return 1
    if failures:
        print(f"reconcile: {failures} case(s) did not reproduce")
        return 1
    return 0


def run_process(args) -> int:
    try:
        suite = load_suite(project_root_dir / args.suite)
        binary = resolve_out_file(args.build_subdir, "alcy", no_build=args.no_build)
    except SuiteError as e:
        print(f"error: {e}")
        return -1

    selected = (
        {name.strip() for name in args.cases.split(",") if name.strip()}
        if args.cases
        else None
    )
    cases = [c for c in suite if selected is None or c["id"] in selected]
    if not cases:
        print(f"error: no case matched {args.cases!r}")
        return -1

    fixtures_dir = project_root_dir / args.fixtures
    records = []
    for case in cases:
        try:
            if case.get("kind") == "compiler-lsp-session":
                record = measure_lsp_session(
                    case,
                    binary,
                    fixtures_dir,
                    args.build_subdir,
                    args.build_mode or infer_build_mode(args.build_subdir),
                )
            else:
                record = measure(
                    case,
                    binary,
                    fixtures_dir,
                    args.build_subdir,
                    args.build_mode or infer_build_mode(args.build_subdir),
                )
        except SuiteError as e:
            print(f"error: {e}")
            return -1
        records.append(record)
        stats = record["stats"]
        print(
            f"{record['benchmark_id']}: p50 {stats['p50'] / 1e6:.2f}ms "
            f"min {stats['min'] / 1e6:.2f}ms over {stats['count']} runs"
        )

    if args.output:
        path = Path(args.output)
        append_jsonl(path, records)
        print(f"wrote {len(records)} record(s) to {path}")
    return 0


def main() -> int:
    sys.stdout.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(
        description="Time the alcy compiler itself: as a process, in process, "
        "or as an editor session."
    )
    sub = parser.add_subparsers(dest="command", required=True)

    process = sub.add_parser("process", help="time the alcy binary as a process")
    micro = sub.add_parser(
        "micro", help="time compiler phases in process, with no file in the way"
    )
    smoke = sub.add_parser(
        "smoke",
        help="check the engine produced a full, well-formed result",
    )
    rec = sub.add_parser(
        "reconcile",
        help="check that the engine reproduces, and show it beside a run",
    )

    for target in (process, micro):
        target.add_argument(
            "--build-subdir",
            default="build",
            help="Subdirectory inside out/ holding the binary (default: build)",
        )
        fresh.add_no_build(target)
        target.add_argument(
            "--cases", default="", help="Comma-separated case ids to run"
        )
        target.add_argument("--output", default="", help="JSONL file to append to")
        target.add_argument(
            "--build-mode",
            default="",
            help="debug or release, recorded with the figures "
            "(default: read from --build-subdir)",
        )
    process.add_argument(
        "--suite",
        default="benchmarks/suites/compiler.toml",
        help="Suite file, relative to the project root",
    )
    process.add_argument(
        "--fixtures",
        default="benchmarks/fixtures",
        help="Fixture root, relative to the project root",
    )
    for target in (smoke, rec):
        target.add_argument(
            "--build-subdir",
            default="build",
            help="Subdirectory inside out/ holding both binaries (default: build)",
        )
        fresh.add_no_build(target)
    rec.add_argument(
        "--build-mode",
        default="",
        help="Build the figures came from (default: read from --build-subdir)",
    )
    rec.add_argument(
        "--tolerance",
        type=float,
        default=REPRODUCIBILITY_TOLERANCE,
        help="How far two runs of a case may differ (default %(default)s)",
    )
    log.add_verbose(smoke)

    timing.add_argument(parser)
    args = parser.parse_args()
    timing.configure(args.timings)
    timing.mark("setup")
    if args.command == "smoke":
        code = run_smoke(args.build_subdir, args.verbose, no_build=args.no_build)
    elif args.command == "reconcile":
        mode = args.build_mode or infer_build_mode(args.build_subdir)
        code = run_reconcile(args.build_subdir, mode, args.tolerance, args.no_build)
    elif args.command == "micro":
        mode = args.build_mode or infer_build_mode(args.build_subdir)
        code = run_micro(
            args.build_subdir, mode, args.output, args.cases, args.no_build
        )
    else:
        code = run_process(args)
    timing.mark(args.command)
    return code


if __name__ == "__main__":
    sys.exit(main())
