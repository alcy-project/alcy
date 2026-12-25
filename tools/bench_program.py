#!/usr/bin/env python3

# Copyright 2026 The Alcy Project Authors
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""Benchmarks for the code alcy generates.

Times the binary a fixture builds, not the compiler that built it: the
build runs once, before any repetition, and is never part of a sample.
This is the counterpart of bench_compiler.py (what the compiler costs)
and the answer to "did this change make generated code slower".

Cases are declared in benchmarks/suites/program.toml and run a fixture
directory under benchmarks/fixtures/. `run` is executed from the scratch
copy of the fixture, so `out/app` names the binary the build just wrote
there. The command is an argument vector, never a shell string.

Results are written as JSONL, one record per case. Compare two files
with `tools/bench_compare.py`.

    uv run ./tools/bench_program.py run --cases program/sort-vec-10k
    uv run ./tools/bench_program.py smoke
"""

import argparse
import subprocess
import sys
import tempfile
import time
import tomllib
from pathlib import Path

from bench_common import (
    SCHEMA_VERSION,
    SuiteError,
    append_jsonl,
    environment,
    fixture_digest,
    infer_build_mode,
    prepare_workspace,
    resolve_out_file,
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
        for key in (
            "id",
            "fixture",
            "build",
            "run",
            "expected_exit",
            "expected_stdout",
        ):
            if key not in case:
                raise SuiteError(f"{path}: case is missing {key!r}: {case}")
        for key in ("build", "run"):
            if not isinstance(case[key], list) or not all(
                isinstance(a, str) for a in case[key]
            ):
                raise SuiteError(
                    f"{path}: {case['id']}: {key} must be a list of strings"
                )
            if not case[key]:
                raise SuiteError(f"{path}: {case['id']}: {key} must not be empty")
        if not isinstance(case["expected_stdout"], str):
            raise SuiteError(f"{path}: {case['id']}: expected_stdout must be a string")
    return cases


def run_once_capture(argv: list[str], cwd: Path) -> tuple[int, int, str]:
    start = time.perf_counter_ns()
    proc = subprocess.run(
        argv, cwd=cwd, capture_output=True, text=True, encoding="utf-8"
    )
    return time.perf_counter_ns() - start, proc.returncode, proc.stdout


def build_once(case: dict, alcy: Path, cwd: Path) -> Path:
    """Build the fixture in place; the build is never part of a sample."""
    argv = [str(alcy), *case["build"]]
    proc = subprocess.run(
        argv, cwd=cwd, capture_output=True, text=True, encoding="utf-8"
    )
    if proc.returncode != 0:
        detail = (proc.stderr or proc.stdout).strip()
        raise SuiteError(f"{case['id']}: build failed: {detail}")
    binary = cwd / case["run"][0]
    if not binary.is_file():
        raise SuiteError(
            f"{case['id']}: {case['run'][0]} was not produced by the build"
        )
    return binary


def check_run(case: dict, code: int, stdout: str) -> str | None:
    """The verdict on one run; None when the run is the one the case expects."""
    if code != case["expected_exit"]:
        return f"exit {code}, want {case['expected_exit']}"
    if stdout != case["expected_stdout"]:
        return (
            f"stdout does not match: want {case['expected_stdout']!r}, got {stdout!r}"
        )
    return None


def measure(
    case: dict,
    alcy: Path,
    fixtures_dir: Path,
    build_subdir: str,
    build_mode: str,
) -> dict:
    repetitions = int(case.get("repetitions", 25))
    warmup = int(case.get("warmup", 5))

    with tempfile.TemporaryDirectory(prefix="alcy_program_bench_") as scratch:
        work_dir = Path(scratch)
        # The digest is of the checked-in fixture, not of the scratch
        # copy: it identifies the input, and the copy is byte-identical.
        digest = fixture_digest(fixtures_dir / case["fixture"])
        cwd = prepare_workspace(case, fixtures_dir, work_dir)
        binary = build_once(case, alcy, cwd)
        # environment() reports the file it is handed, so passing the
        # built binary records the generated binary's size, not alcy's.
        env = environment(binary, build_subdir, build_mode)

        run_argv = list(case["run"])
        for _ in range(warmup):
            _, code, stdout = run_once_capture(run_argv, cwd)
            if problem := check_run(case, code, stdout):
                raise SuiteError(f"{case['id']}: {problem}")

        samples_ns: list[int] = []
        for _ in range(repetitions):
            elapsed, code, stdout = run_once_capture(run_argv, cwd)
            if problem := check_run(case, code, stdout):
                raise SuiteError(f"{case['id']}: {problem}")
            samples_ns.append(elapsed)

    record = {
        "schema_version": SCHEMA_VERSION,
        "benchmark_id": case["id"],
        "kind": "program",
        # The run arguments, not the build: the build is the same for
        # every run of a case and is recorded separately.
        "command": run_argv,
        "build": list(case["build"]),
        "fixture_digest": digest,
        "repetitions": repetitions,
        "warmup": warmup,
        "samples_ns": samples_ns,
        "stats": summarize(samples_ns),
    }
    record.update(env)
    return record


def run_case(args) -> int:
    try:
        suite = load_suite(project_root_dir / args.suite)
        alcy = resolve_out_file(args.build_subdir, "alcy", no_build=args.no_build)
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
    build_mode = args.build_mode or infer_build_mode(args.build_subdir)
    records = []
    for case in cases:
        try:
            record = measure(case, alcy, fixtures_dir, args.build_subdir, build_mode)
        except SuiteError as e:
            print(f"error: {e}")
            return -1
        records.append(record)
        stats = record["stats"]
        print(
            f"{record['benchmark_id']}: p50 {stats['p50'] / 1e6:.3f}ms "
            f"min {stats['min'] / 1e6:.3f}ms over {stats['count']} runs "
            f"({record['binary_bytes']} bytes)"
        )

    if args.output:
        path = Path(args.output)
        append_jsonl(path, records)
        print(f"wrote {len(records)} record(s) to {path}")
    return 0


def run_smoke(args) -> int:
    """Builds each case once and runs it once.

    Shape, not speed: the run's exit code and stdout must match the
    suite, which is all a machine nobody controls may be asked. The
    generated binary's size is reported, not judged.
    """
    try:
        suite = load_suite(project_root_dir / args.suite)
        alcy = resolve_out_file(args.build_subdir, "alcy", no_build=args.no_build)
    except SuiteError as e:
        print(f"error: {e}")
        return -1

    fixtures_dir = project_root_dir / args.fixtures
    problems = []
    with tempfile.TemporaryDirectory(prefix="alcy_program_smoke_") as scratch:
        work = Path(scratch)
        for case in suite:
            try:
                cwd = prepare_workspace(case, fixtures_dir, work)
                binary = build_once(case, alcy, cwd)
                _, code, stdout = run_once_capture(list(case["run"]), cwd)
            except SuiteError as e:
                problems.append(str(e))
                continue
            if problem := check_run(case, code, stdout):
                problems.append(f"{case['id']}: {problem}")
            elif args.verbose:
                print(
                    f"       {case['id']}: exit {code}, stdout matches, "
                    f"{binary.stat().st_size} bytes"
                )

    if problems:
        for problem in problems:
            print(f"BAD    {problem}")
        return 1
    print(f"ok     {len(suite)} program case(s) built and ran")
    return 0


def main() -> int:
    sys.stdout.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(
        description="Time the binaries alcy generates, not the compiler."
    )
    sub = parser.add_subparsers(dest="command", required=True)

    run = sub.add_parser("run", help="build each case once, then time the binary")
    smoke = sub.add_parser("smoke", help="build each case once and check one run")

    for target in (run, smoke):
        target.add_argument(
            "--build-subdir",
            default="build",
            help="Subdirectory inside out/ holding the alcy binary (default: build)",
        )
        fresh.add_no_build(target)
        target.add_argument(
            "--suite",
            default="benchmarks/suites/program.toml",
            help="Suite file, relative to the project root",
        )
        target.add_argument(
            "--fixtures",
            default="benchmarks/fixtures",
            help="Fixture root, relative to the project root",
        )
    run.add_argument("--cases", default="", help="Comma-separated case ids to run")
    run.add_argument("--output", default="", help="JSONL file to append to")
    run.add_argument(
        "--build-mode",
        default="",
        help="debug or release, recorded with the figures "
        "(default: read from --build-subdir)",
    )
    log.add_verbose(smoke)

    timing.add_argument(parser)
    args = parser.parse_args()
    timing.configure(args.timings)
    timing.mark("setup")
    if args.command == "smoke":
        code = run_smoke(args)
    else:
        code = run_case(args)
    timing.mark(args.command)
    return code


if __name__ == "__main__":
    sys.exit(main())
