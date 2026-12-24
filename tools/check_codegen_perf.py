#!/usr/bin/env python3

# Copyright 2026 The Alcy Project Authors
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""Checks the instruction count of generated programs against a base tree.

The compiler's own cost is checked by `check_perf.py`. This gate asks the
other question: did a change make the programs alcy generates do more
work? A corpus of small, deterministic programs lives in
`benchmarks/codegen/cases/`, each with a fixed expected answer so a
count is never read from a program that did the wrong thing.

Both binaries are built from the same case source, one at the base
revision and one at HEAD, and retired instructions are compared per case
using the shared measurement primitives. Like `check_perf.py`, the gate
reports rather than fails: a case whose delta passes the warn threshold
is reported as warned, and the run still passes.

Exit codes: 0 the cases are measured, 1 a case could not be measured,
2 the check could not run.

    uv run tools/check_codegen_perf.py --base main
    uv run tools/check_codegen_perf.py --base HEAD~5 --verbose
"""

from __future__ import annotations

import argparse
import concurrent.futures
import os
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from cases.config import Expect  # noqa: E402
from cases.exec.program import compare_streams  # noqa: E402
from cases.runner import case_environment, discover, stage  # noqa: E402
from utils import baseline, log, table, timing  # noqa: E402
from utils.measure import instructions, run_program  # noqa: E402
from utils.paths import project_root_dir  # noqa: E402

GATE_DIR = project_root_dir / "out" / "check-codegen-perf"
CASE_ROOT = project_root_dir / "benchmarks" / "codegen" / "cases"


def build_case(
    alcy: Path, case, work: Path, env: dict[str, str]
) -> tuple[Path | None, str]:
    """Builds one case into its staged directory."""
    is_package = (work / "alcy.toml").is_file()
    target = "." if is_package else "main.al"
    command = "build" if is_package else "compile"
    exe_name = "main_exe.exe" if os.name == "nt" else "main_exe"
    argv = [str(alcy), command, target, *case.program.build_args, "-o", exe_name]
    try:
        done = subprocess.run(
            argv,
            cwd=work,
            capture_output=True,
            text=True,
            errors="replace",
            env=env,
            timeout=300,
        )
    except subprocess.TimeoutExpired:
        return None, "build timed out"
    if done.returncode != 0:
        return None, (
            f"build failed: exit={done.returncode}\n"
            f"--- stdout ---\n{done.stdout}\n--- stderr ---\n{done.stderr}"
        )
    exe = work / exe_name
    if not exe.is_file():
        return None, f"build produced no {exe_name}"
    return exe, ""


def measure_case(
    alcy: Path, case, label: str, env: dict[str, str], reps: int
) -> tuple[int | None, str]:
    """Builds, validates and measures one case with one compiler."""
    work = stage(f"codegen-{label}", case)
    exe, why = build_case(alcy, case, work, env)
    if exe is None:
        return None, why
    step = case.program
    try:
        observed = run_program([str(exe)], cwd=work, input_text=step.input, timeout=60)
    except subprocess.TimeoutExpired:
        return None, "run timed out"
    expect = step.expect or Expect(exit=0)
    problems, _ = compare_streams(expect.exit, expect.stdout, (), (), (), observed)
    if problems:
        return None, "; ".join(problems)
    return instructions([str(exe)], cwd=work, reps=reps, reduce="min"), ""


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "--base",
        default="",
        help="revision to compare against"
        " (default: the merge-base with main; skipped when there is none)",
    )
    parser.add_argument(
        "--warn-percent",
        type=float,
        default=2.0,
        help="delta that warns on a row (default: 2.0)",
    )
    parser.add_argument(
        "--reps",
        type=int,
        default=1,
        help="instruction measurements per row, keeping the minimum",
    )
    parser.add_argument("--jobs", type=int, default=0, help="parallel cases")
    parser.add_argument("--keep-base", action="store_true")
    parser.add_argument(
        "--cc-wrapper",
        metavar="COMMAND",
        default="",
        help="passed through to build.py --cc-wrapper (e.g. ccache)",
    )
    log.add_verbose(parser)
    timing.add_argument(parser)
    args = parser.parse_args()
    timing.configure(args.timings)

    if not CASE_ROOT.is_dir():
        return log.die(f"codegen corpus not found: {CASE_ROOT}")
    selected = [
        case for _root, case in discover([CASE_ROOT], None) if case.program is not None
    ]
    if not selected:
        return log.die("the codegen corpus has no program cases")

    base_ref = baseline.resolve_base(args.base)
    if base_ref is None:
        print("check_codegen_perf: skip (no base revision to compare against)")
        return 0

    head = baseline.build_tree(project_root_dir, args.cc_wrapper)
    base = baseline.prepare_base(
        base_ref, args.keep_base, GATE_DIR, cc_wrapper=args.cc_wrapper
    )
    timing.mark("build compilers")

    jobs = args.jobs or min(os.cpu_count() or 2, 4)
    env = case_environment()
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        before = list(
            pool.map(
                lambda case: measure_case(base, case, "base", env, args.reps),
                selected,
            )
        )
        after = list(
            pool.map(
                lambda case: measure_case(head, case, "head", env, args.reps),
                selected,
            )
        )
    timing.mark("measure")

    result = log.CheckResult("codegen-perf")
    rows = []
    failed = []
    improved = []
    warned = []
    for case, (b, b_why), (a, a_why) in zip(selected, before, after, strict=True):
        if b is None or a is None:
            detail = b_why or a_why
            rows.append([case.name, "n/a", "n/a", "n/a", "FAIL"])
            result.record(case.name, False, detail)
            failed.append(case.name)
            continue
        delta = (a - b) / b * 100
        if delta > args.warn_percent:
            status = "warn"
            warned.append(case.name)
        elif delta < -args.warn_percent:
            status = "improved"
            improved.append(case.name)
        else:
            status = "ok"
        rows.append([case.name, f"{b:,}", f"{a:,}", f"{delta:+.2f}%", status])
        result.record(case.name, True)
    if args.verbose:
        table.print_table(["row", "base", "head", "delta", "status"], rows, "lrrrl")
    logger = log.Logger(args.verbose)
    for name, ok, detail in result.cases:
        logger.case(name, ok, detail)
    if failed:
        print(f"check_codegen_perf: FAIL ({', '.join(failed)})")
        return 1
    print(f"check_codegen_perf: pass ({len(improved)} improved, {len(warned)} warned)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
