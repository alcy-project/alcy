#!/usr/bin/env python3

# Copyright 2026 The Alcy Project Authors
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""Shared pieces of the benchmark runners.

The runners measure different things - `bench_compiler.py` the alcy
binary, `bench_program.py` a binary the fixture built - but they agree
on the parts that decide whether two numbers may be looked at together:
the fixture digest, the workspace a case runs in, the summary of a set
of samples, the environment a number was taken in, and the comparison
of two record files. Those live here so no runner grows its own copy.

Records are JSONL, one object per case. `kind` says which runner wrote
it; a comparison never lines records of different work up against each
other, and the comparison keys below are what "the same work" means.
"""

import hashlib
import json
import platform
import shutil
import statistics
import subprocess
import time
from pathlib import Path

from utils import fresh
from utils.paths import project_root_dir

SCHEMA_VERSION = 1


class SuiteError(Exception):
    """A suite file that does not describe a runnable case set."""


def fixture_digest(fixture_dir: Path) -> str:
    """Digest of every file's path and bytes, in a stable order.

    Recorded with the result so a comparison can refuse to line up two
    runs whose inputs were not the same inputs.
    """
    digest = hashlib.sha256()
    for path in sorted(p for p in fixture_dir.rglob("*") if p.is_file()):
        digest.update(path.relative_to(fixture_dir).as_posix().encode())
        digest.update(path.read_bytes())
    return digest.hexdigest()[:16]


def prepare_workspace(case: dict, fixtures_dir: Path, work_dir: Path) -> Path:
    """A private copy of the fixture, so nothing leaks between runs.

    A case that writes its output into the fixture would otherwise leave
    a file that changes what the next repetition measures.
    """
    source = fixtures_dir / case["fixture"]
    if not source.is_dir():
        raise SuiteError(f"fixture not found: {source}")
    target = work_dir / case["id"].replace("/", "_")
    shutil.copytree(source, target)
    (target / "out").mkdir(exist_ok=True)
    return target


def run_once(argv: list[str], cwd: Path) -> tuple[float, int]:
    start = time.perf_counter_ns()
    proc = subprocess.run(
        argv, cwd=cwd, capture_output=True, text=True, encoding="utf-8"
    )
    elapsed = time.perf_counter_ns() - start
    return elapsed, proc.returncode


def summarize(samples_ns: list[int]) -> dict:
    ordered = sorted(samples_ns)
    return {
        "count": len(ordered),
        "min": ordered[0],
        "p50": int(statistics.median(ordered)),
        "mean": round(statistics.fmean(ordered), 1),
        "max": ordered[-1],
        "stddev": round(statistics.stdev(ordered), 1) if len(ordered) > 1 else 0.0,
    }


def environment(binary: Path, build_subdir: str, build_mode: str) -> dict:
    """What the numbers are only comparable within.

    A shared CI runner is not a stable measurement environment, so the
    comparison refuses records that disagree rather than averaging them.
    `binary` is what `binary_bytes` reports: for a compiler record that
    is the compiler, for a program record the generated binary.
    """
    return {
        "target": f"{platform.system().lower()}-{platform.machine()}",
        "build_subdir": build_subdir,
        "build_mode": build_mode,
        "binary_bytes": binary.stat().st_size,
    }


def infer_build_mode(build_subdir: str) -> str:
    """release or debug, as the build directory recorded it.

    The directory's name says nothing: the CI matrix builds both a debug
    and a release compiler into `out/build` and distinguishes them with
    `--mode`. `gn gen` wrote the flags that were actually used into
    `args.gn`, so that is what is asked. Guessing from the name got this
    wrong in the first CI run, and the run it got wrong measured a debug
    build's timings and called them a compiler's.
    """
    args = project_root_dir / "out" / build_subdir / "args.gn"
    try:
        text = args.read_text(encoding="utf-8")
    except OSError:
        return "unknown"
    for line in text.splitlines():
        stripped = line.strip()
        if stripped.startswith("is_debug"):
            return "debug" if stripped.endswith("true") else "release"
    return "unknown"


def resolve_out_file(build_subdir: str, name: str, no_build: bool = False) -> Path:
    """The named file in out/<build_subdir>, fresh, with the Windows fallback.

    The file's name is also the ninja target that builds it, so asking
    for the file asks for the build; --no-build takes the directory as
    it stands instead.
    """
    if not no_build:
        fresh.ensure_fresh(build_subdir, name)
    candidate = project_root_dir / "out" / build_subdir / name
    if not candidate.is_file():
        candidate = candidate.with_suffix(".exe")
    if not candidate.is_file():
        raise SuiteError(f"{name} not found in out/{build_subdir}/")
    return candidate


def load_jsonl(path: Path) -> list[dict]:
    records = []
    with open(path, encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if line:
                records.append(json.loads(line))
    return records


def append_jsonl(path: Path, records: list[dict]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with open(path, "a", encoding="utf-8") as f:
        for record in records:
            f.write(json.dumps(record) + "\n")


def check_records_shape(
    records: list[dict], *, kinds: set[str], require_clock: bool = False
) -> list[str]:
    """The parts of a smoke check every record must satisfy.

    Says nothing about how fast anything was: it looks at the shape of
    what came out, so a case that stopped being measured, a clock that
    read zero, or a batch that collected nothing all fail. `require_clock`
    is for records the in-process engine wrote, which name the clock they
    used; the runners that measure a whole process do not.
    """
    problems = []
    for record in records:
        name = record.get("benchmark_id", "<unknown>")
        stats = record.get("stats") or {}
        samples = record.get("samples_ns") or []
        if record.get("kind") not in kinds:
            problems.append(
                f"{name}: kind {record.get('kind')!r} is not one of {sorted(kinds)}"
            )
        if len(samples) != stats.get("count"):
            problems.append(
                f"{name}: {len(samples)} samples but count {stats.get('count')}"
            )
        if not samples:
            problems.append(f"{name}: collected no sample")
        elif not stats.get("p50", 0) > 0:
            problems.append(f"{name}: p50 is {stats.get('p50')}")
        if not record.get("fixture_digest"):
            problems.append(f"{name}: no fixture digest")
        if require_clock and not (record.get("metadata") or {}).get("clock"):
            problems.append(f"{name}: no clock named")
    return problems


# The fields that must agree before two numbers describe the same work.
# Anything not listed here (samples, statistics) is what is compared.
# The build directory is one of them: a debug binary and a release binary
# are two different programs, so their timings are not a before and after.
# `build` is the compile command a program record was produced with; a
# record without it (compiler records) compares equal on that key to
# another record without it. A record kind is not one of them: it names
# which runner wrote the record, not which work was measured.
COMPARABLE = (
    "benchmark_id",
    "fixture_digest",
    "command",
    "build",
    "target",
    "build_subdir",
    "build_mode",
)


def compare(before_path: Path, after_path: Path) -> int:
    before = {r["benchmark_id"]: r for r in load_jsonl(before_path)}
    after = {r["benchmark_id"]: r for r in load_jsonl(after_path)}

    removed = sorted(set(before) - set(after))
    added = sorted(set(after) - set(before))
    for name in removed:
        print(f"REMOVED {name}")
    for name in added:
        print(f"ADDED   {name}")

    rows = 0
    for name in sorted(set(before) & set(after)):
        old, new = before[name], after[name]
        mismatch = [f for f in COMPARABLE if old.get(f) != new.get(f)]
        if mismatch:
            print(f"SKIP    {name}: differs in {', '.join(mismatch)}")
            continue
        old_p50 = old["stats"]["p50"]
        new_p50 = new["stats"]["p50"]
        delta = 100.0 * (new_p50 - old_p50) / old_p50 if old_p50 else 0.0
        print(
            f"{name}: p50 {old_p50 / 1e6:.2f}ms -> {new_p50 / 1e6:.2f}ms "
            f"({delta:+.1f}%)"
        )
        rows += 1

    if not rows:
        print("compare: no comparable cases")
        return 1
    return 0
