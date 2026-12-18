#!/usr/bin/env python3

# Copyright 2026 The Alcy Project Authors
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""Checks that optimization does not change what a program answers.

Every program case is built twice from the same source: once with the
middle end off and once with it on, both through the selected backend
(LLVM by default) so the axis under test is the optimizer rather than
the backend. The two runs
must agree on exit status, stdout and stderr.

Expectations live in the cases and are checked by `check_cases.py`; this
gate asks the separate question the other tools do not: whether an
optimization changed behavior. A fact that is proved wrongly, a rewrite
that drops a check, and a layout assumption that is not sound all show
up here as a difference between the two builds.

Exit codes: 0 the tree passes, 1 a case differed, 2 the check could not
run.

    uv run tools/check_opt_diff.py
    uv run tools/check_opt_diff.py --cases-root=samples --verbose
"""

from __future__ import annotations

import argparse
import concurrent.futures
import os
import subprocess
import sys
import time
import tomllib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from cases.runner import case_environment, discover, stage  # noqa: E402

CONFIG_PATH = Path(__file__).resolve().parent / "check_opt_diff.toml"
from utils import log, table, timing  # noqa: E402
from utils.measure import ProgramRun, compare_runs, run_program  # noqa: E402
from utils.paths import project_root_dir  # noqa: E402


def alcy_binary(build_subdir: str) -> Path:
    binary = project_root_dir / "out" / build_subdir / "alcy"
    if not binary.is_file():
        binary = binary.with_suffix(".exe")
    return binary


def build_and_run(
    alcy: Path,
    case,
    work: Path,
    env: dict[str, str],
    profile: str,
    backend: str,
) -> tuple[ProgramRun | None, int, str]:
    """Builds one case with the given optimizer setting and runs it."""
    step = case.program
    if step is None:
        return None, 0, "case has no program step"
    is_package = (work / "alcy.toml").is_file()
    if not is_package and not (work / "main.al").is_file():
        return None, 0, "no main.al found"
    target = "." if is_package else "main.al"
    if step.member:
        # A suite-shaped case builds and runs one member: the suite
        # manifest cannot take an output path (it has every member's
        # artifact to name), so the member is the target and the
        # executable lands where the runner holds it.
        if not is_package:
            return None, 0, "[program] member needs a suite manifest"
        if not (work / step.member / "alcy.toml").is_file():
            return None, 0, f"[program] member '{step.member}' has no manifest"
        target = step.member
    command = "build" if is_package else "compile"
    exe_name = "main_exe.exe" if os.name == "nt" else "main_exe"
    # The case may name its own profile or optimization setting. The
    # sweep owns both axes, so those flags are removed rather than
    # allowed to conflict with the ones appended below.
    own_args = []
    skip_next = False
    for arg in step.build_args:
        if skip_next:
            skip_next = False
            continue
        if arg in ("--profile", "--optimize"):
            skip_next = True
            continue
        if (
            arg == "--release"
            or arg.startswith("--profile=")
            or arg.startswith("--optimize=")
        ):
            continue
        own_args.append(arg)
    argv = [
        str(alcy),
        command,
        target,
        *own_args,
        f"--backend={backend}",
        f"--profile={profile}",
        "--overflow-checks=on",
        "-o",
        exe_name,
    ]
    around = time.monotonic()
    try:
        built = subprocess.run(
            argv,
            cwd=work,
            capture_output=True,
            text=True,
            errors="replace",
            env=env,
            timeout=180,
        )
    except subprocess.TimeoutExpired:
        return None, 0, f"build with profile={profile} timed out"
    if built.returncode != 0:
        return (
            None,
            0,
            (
                f"build with profile={profile} failed: exit={built.returncode}\n"
                f"--- stdout ---\n{built.stdout}\n--- stderr ---\n{built.stderr}"
            ),
        )
    exe = work / exe_name
    if not exe.is_file():
        return None, 0, f"build with profile={profile} produced no {exe_name}"
    elapsed = int((time.monotonic() - around) * 1000)
    try:
        return (
            run_program([str(exe)], cwd=work, input_text=step.input, timeout=60),
            elapsed,
            "",
        )
    except subprocess.TimeoutExpired:
        return None, elapsed, f"run with profile={profile} timed out"


def check_case(
    alcy: Path, case, env: dict[str, str], backend: str
) -> tuple[bool, str, int, int, bool]:
    """Runs both profiles of one case and compares answers and build cost.

    The last flag says the failure came from comparing two successful
    runs, which is the only failure an allowance may accept.
    """
    off = stage("opt-diff-debug", case)
    on = stage("opt-diff-release", case)
    before, debug_ms, why = build_and_run(alcy, case, off, env, "debug", backend)
    if before is None:
        return False, why, debug_ms, 0, False
    after, release_ms, why = build_and_run(alcy, case, on, env, "release", backend)
    if after is None:
        return False, why, debug_ms, release_ms, False
    problems = compare_runs(before, after)
    detail = ""
    if problems:
        detail = "; ".join(problems)
        detail += (
            f"\n  debug:   exit={before.exit} stdout={before.stdout!r}"
            f" stderr={before.stderr!r}"
            f"\n  release: exit={after.exit} stdout={after.stdout!r}"
            f" stderr={after.stderr!r}"
        )
    return not problems, detail, debug_ms, release_ms, True


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "--cases-root",
        action="append",
        default=[],
        help="case root to include (default: e2e/cases and samples)",
    )
    parser.add_argument(
        "--build-subdir",
        default="build",
        help="out subdirectory holding the alcy binary (default: build)",
    )
    parser.add_argument("--jobs", type=int, default=0, help="parallel cases")
    parser.add_argument(
        "--backend",
        default="llvm",
        help="backend used for both profiles of every case (default: llvm)",
    )
    parser.add_argument(
        "--limit", type=int, default=0, help="run at most this many cases"
    )
    parser.add_argument(
        "--compile-ratio",
        type=float,
        default=10.0,
        help="release/debug build time ratio that fails a case (default: 10)",
    )
    log.add_verbose(parser)
    timing.add_argument(parser)
    args = parser.parse_args()
    timing.configure(args.timings)

    roots = [project_root_dir / root for root in args.cases_root] or [
        project_root_dir / "e2e" / "cases",
        project_root_dir / "samples",
    ]
    for root in roots:
        if not root.is_dir():
            return log.die(f"case root not found: {root}")

    alcy = alcy_binary(args.build_subdir)
    if not alcy.is_file():
        return log.die(f"alcy binary not found in out/{args.build_subdir}/")

    allowed: dict[str, str] = {}
    compile_allowed: dict[str, str] = {}
    if CONFIG_PATH.is_file():
        with CONFIG_PATH.open("rb") as handle:
            data = tomllib.load(handle)
        allowed = {entry["case"]: entry["reason"] for entry in data.get("allow", [])}
        compile_allowed = {
            entry["case"]: entry["reason"] for entry in data.get("compile_allow", [])
        }

    selected = []
    for root_label, case in discover(roots, None):
        if case.program is None:
            continue
        if case.program.backend or case.program.target:
            continue
        selected.append((root_label, case))
    timing.mark("discover")

    if args.limit:
        selected = selected[: args.limit]
    jobs = args.jobs or min(os.cpu_count() or 2, 4)
    env = case_environment()
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        outcomes = list(
            pool.map(
                lambda item: check_case(alcy, item[1], env, args.backend),
                selected,
            )
        )
    timing.mark("run")

    result = log.CheckResult("opt-diff")
    rows = []
    for (_root, case), (ok, detail, debug_ms, release_ms, compared) in zip(
        selected, outcomes, strict=True
    ):
        ratio = release_ms / debug_ms if debug_ms else 0.0
        too_slow = ratio > args.compile_ratio
        if too_slow and case.name not in compile_allowed:
            ok = False
            detail = (
                f"release build {ratio:.1f}x the debug build "
                f"({release_ms} ms vs {debug_ms} ms)"
            )
        elif too_slow:
            result.note(
                f"{case.name}: accepted build time: {compile_allowed[case.name]}"
            )
        if not ok and compared and case.name in allowed:
            result.note(f"{case.name}: accepted difference: {allowed[case.name]}")
            ok = True
        status = "ok" if ok else "FAIL"
        rows.append(
            [case.name, f"{debug_ms:,}", f"{release_ms:,}", f"{ratio:.2f}", status]
        )
        result.record(case.name, ok, detail if not ok else "")
    table.print_table(
        ["case", "debug ms", "release ms", "ratio", "status"], rows, "lrrrl"
    )
    logger = log.Logger(args.verbose)
    for note in result.notes:
        print(f"NOTE {note}")
    for name, ok, detail in result.cases:
        logger.case(name, ok, detail)
    return logger.summary(result.label, len(selected))


if __name__ == "__main__":
    sys.exit(main())
