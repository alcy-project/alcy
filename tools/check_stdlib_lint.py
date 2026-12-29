#!/usr/bin/env python3

# Copyright 2026 The Alcy Project Authors
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""Gate lint findings on the std project, the samples, and the e2e cases.

`alcy lint --deny-warnings` runs over a source the same way the compiler
reads it, so a lint finding fails here rather than shipping to every
program that imports it. The gate exists for the rules added later: a
new rule that fires has to be answered by fixing the source or, where
the finding is the case's point, silencing that item with a reasoned
`#[allow]`.

The e2e half selects cases by verdict, not by name: a case with a
`[program]`, or a `[cli]` that expects exit 0 and is not itself a lint
case. A handful of cases exist to produce a specific compiler warning
or a frontend error; those are named below with a reason, and every
other case must lint clean under --deny-warnings.
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from cases.config import Case, read_case
from cases.runner import case_environment
from utils import fresh, log
from utils.paths import project_root_dir

# Cases whose point is a compiler warning or a frontend error, so
# --deny-warnings would fail them for the reason the case exists.
# Each entry is the case name mapped to that reason; every other
# selected e2e case must lint clean.
LINT_EXCEPTIONS: dict[str, str] = {
    "ok-run-lib-unselected": (
        "intentional frontend error: a lib artifact is not in [modules]"
    ),
    "warn-build-reports": ("case expects a compiler must-use warning (analyzer:21)"),
    "warn-dead-file": "case expects a dead-file warning (pipeline:11)",
    "warn-fmt-conversion": "case expects a fmt conversion warning (analyzer:45)",
    "warn-format-conversion": (
        "case expects a format conversion warning (analyzer:45)"
    ),
    "warn-must-use": "case expects a must-use warning (analyzer:21)",
    "warn-duplicate-import": ("case expects a repeated-import warning (analyzer:55)"),
    "warn-unreachable": "case expects an unreachable warning (lowering:3)",
    "exe-discard-end": (
        "case exercises bare discard and intentionally triggers must-use (analyzer:21)"
    ),
    "exe-fmt-float": (
        "case exercises `{:.2}` sugar and intentionally triggers WC045 (analyzer:45)"
    ),
    "ok-closure-ret": ("case expects an unreachable-expression warning (lowering:3)"),
    "exe-aarch64-asm": (
        "the case spells aarch64 inline asm, which lint on the host cannot accept"
    ),
}


def is_success_case(case: Case) -> bool:
    if case.program is not None:
        return True
    if case.cli is None or case.cli.expect is None:
        return False
    return case.cli.expect.exit == 0 and case.cli.subcommand != "lint"


def discover_success_cases(root: Path) -> list[Case]:
    found: list[Case] = []
    for path in sorted(root.iterdir()):
        if not path.is_dir() or not (path / "case.toml").is_file():
            continue
        case = read_case(path)
        if is_success_case(case):
            found.append(case)
    return found


def stage(case: Case, label: str) -> Path:
    target = project_root_dir / "out" / label / case.name / "case"
    if target.exists():
        shutil.rmtree(target)
    target.parent.mkdir(parents=True, exist_ok=True)
    # A case dir can carry the out/ tree a manual build left behind; the
    # sweep stages sources and lets alcy rebuild its own cache.
    shutil.copytree(case.path, target, ignore=shutil.ignore_patterns("out"))
    return target


def ensure_probe_manifest(work: Path, main: str) -> None:
    if (work / "alcy.toml").is_file():
        return
    (work / "alcy.toml").write_text(
        "[package]\n"
        'name = "probe"\n'
        'version = "0.1.0"\n'
        'license = ""\n\n'
        f'[modules]\ninclude = ["{Path(main).stem}"]\n\n'
        '[dependencies]\n"alcy/std/*" = {}\n\n'
        f'[[bin]]\nname = "probe"\npath = "{main}"\n',
        encoding="utf-8",
    )


def run_lint_json(
    alcy: Path, argv: list[str], cwd: Path, env: dict[str, str]
) -> tuple[int, dict | None, str]:
    proc = subprocess.run(argv, cwd=cwd, capture_output=True, text=True, env=env)
    try:
        doc = json.loads(proc.stdout)
    except Exception:
        tail = (proc.stdout + "\n" + proc.stderr)[-1200:]
        return proc.returncode, None, tail
    return proc.returncode, doc, ""


def format_diagnostics(doc: dict) -> str:
    lines: list[str] = []
    for d in doc.get("diagnostics", []):
        code = d.get("code")
        if isinstance(code, dict):
            code_s = f"{code.get('stage')}:{code.get('local_id')}"
        else:
            code_s = str(code)
        check = d.get("check_name")
        head = f"[{d.get('severity')}] {code_s}"
        if check:
            head += f" ({check})"
        msg = d.get("message", "")
        span = d.get("span")
        loc = ""
        if isinstance(span, dict):
            loc = f" {span.get('file')}+{span.get('offset')}"
        lines.append(f"{head}{loc}: {msg}")
    return "\n".join(lines)


def _lint_result(
    name: str, rc: int, doc: dict | None, err: str
) -> tuple[str, bool, str]:
    if doc is None:
        return name, False, f"lint did not emit JSON (rc={rc}):\n{err}"
    diags = doc.get("diagnostics", [])
    if rc == 0 and not diags and doc.get("status") == "ok":
        return name, True, ""
    detail = format_diagnostics(doc)
    if not detail:
        detail = f"rc={rc} status={doc.get('status')} outcome={doc.get('outcome')}"
    return name, False, detail


def lint_one_case(
    alcy: Path, case: Case, env: dict[str, str], label: str
) -> tuple[str, bool, str]:
    if case.name in LINT_EXCEPTIONS:
        return case.name, True, ""
    work = stage(case, label)
    # A case can run its command from a directory beside the case root:
    # the completion cases keep their package in `probe/` and name it as
    # the command's cwd, so the lint reads the package where the case
    # runs it.
    if case.cli is not None and case.cli.cwd:
        work = work / case.cli.cwd
    if (work / "alcy.toml").is_file():
        rc, doc, err = run_lint_json(
            alcy, [str(alcy), "lint", "--deny-warnings", "--json", "."], work, env
        )
        name, ok, detail = _lint_result(case.name, rc, doc, err)
    else:
        main = work / "main.al"
        if not main.is_file():
            al_files = sorted(work.glob("*.al"))
            main = al_files[0] if al_files else None
        if main is not None:
            # Single-file case: lint in an isolated probe so nested case
            # dirs staged alongside do not leak into the module set.
            with tempfile.TemporaryDirectory(prefix="alcy_lint_case_") as tmp:
                probe = Path(tmp)
                shutil.copyfile(main, probe / main.name)
                ensure_probe_manifest(probe, main.name)
                rc, doc, err = run_lint_json(
                    alcy,
                    [str(alcy), "lint", "--deny-warnings", "--json", "."],
                    probe,
                    env,
                )
            name, ok, detail = _lint_result(case.name, rc, doc, err)
        else:
            # No top-level source: lint package-shaped subdirectories (a
            # multi-root case keeps its packages under named dirs).
            dirs = sorted(p for p in work.iterdir() if (p / "alcy.toml").is_file())
            if not dirs:
                return case.name, False, "no alcy.toml or .al file to lint"
            name, ok, detail = case.name, True, ""
            for d in dirs:
                rc, doc, err = run_lint_json(
                    alcy,
                    [str(alcy), "lint", "--deny-warnings", "--json", "."],
                    d,
                    env,
                )
                name, ok, detail = _lint_result(case.name, rc, doc, err)
                if not ok:
                    break
    if ok:
        # A passing lint keeps no tree; a failing one keeps its staging
        # for reproduction.
        shutil.rmtree(work.parent, ignore_errors=True)
    return name, ok, detail


def lint_std(alcy: Path) -> tuple[bool, str]:
    proc = subprocess.run(
        [str(alcy), "lint", "--deny-warnings"],
        cwd=project_root_dir / "std",
        capture_output=True,
        text=True,
    )
    if proc.returncode == 0:
        return True, ""
    out = (proc.stdout + proc.stderr).strip()
    return False, out[-2000:] if out else f"exit {proc.returncode}"


def lint_sample(alcy: Path, sample_dir: Path, env: dict[str, str]) -> tuple[bool, str]:
    if (sample_dir / "alcy.toml").is_file():
        rc, doc, err = run_lint_json(
            alcy, [str(alcy), "lint", "--deny-warnings", "--json", "."], sample_dir, env
        )
    else:
        main = sample_dir / "main.al"
        if not main.is_file():
            return True, ""  # not a lint target (e.g. README-only)
        with tempfile.TemporaryDirectory(prefix="alcy_lint_sample_") as tmp:
            work = Path(tmp)
            shutil.copyfile(main, work / "main.al")
            ensure_probe_manifest(work, "main.al")
            rc, doc, err = run_lint_json(
                alcy,
                [str(alcy), "lint", "--deny-warnings", "--json", "."],
                work,
                env,
            )
    if doc is None:
        return False, f"lint did not emit JSON (rc={rc}):\n{err}"
    diags = doc.get("diagnostics", [])
    if rc == 0 and not diags and doc.get("status") == "ok":
        return True, ""
    detail = format_diagnostics(doc) or f"rc={rc} status={doc.get('status')}"
    return False, detail


def discover_samples() -> list[Path]:
    out: list[Path] = []
    samples_root = project_root_dir / "samples"
    for path in sorted(samples_root.iterdir()):
        if not path.is_dir():
            continue
        if (path / "alcy.toml").is_file() or (path / "main.al").is_file():
            out.append(path)
    return out


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--build-subdir",
        default="build",
        help="Subdirectory inside out/ holding the alcy binary",
    )
    parser.add_argument("--jobs", type=int, default=0, help="parallel e2e lint jobs")
    parser.add_argument(
        "-v", "--verbose", action="store_true", help="report every case"
    )
    fresh.add_no_build(parser)
    args = parser.parse_args()

    if not args.no_build:
        fresh.ensure_fresh(args.build_subdir, "alcy")
    alcy = fresh.binary_path(args.build_subdir, "alcy")

    env = case_environment()
    result = log.CheckResult("lint")

    # std (project gate, same as before)
    ok, detail = lint_std(alcy)
    result.record("std", ok, detail)

    # samples
    for sample in discover_samples():
        name = f"samples/{sample.name}"
        ok, detail = lint_sample(alcy, sample, env)
        result.record(name, ok, detail)

    # e2e success cases
    cases_root = project_root_dir / "e2e" / "cases"
    selected = discover_success_cases(cases_root)
    jobs = args.jobs or min(os.cpu_count() or 2, 8)
    label = "lint-e2e"
    with ThreadPoolExecutor(max_workers=jobs) as pool:
        rows = list(pool.map(lambda c: lint_one_case(alcy, c, env, label), selected))
    for name, ok, detail in rows:
        result.record(name, ok, detail)

    # summary
    for name in sorted(LINT_EXCEPTIONS):
        result.note(f"exempt: {name} ({LINT_EXCEPTIONS[name]})")
    logger = log.Logger(args.verbose)
    if args.verbose:
        for note in result.notes:
            print(note)
    for name, ok, detail in result.cases:
        logger.case(name, ok, detail)
    # total includes std + samples + selected e2e cases
    total = len(result.cases)
    return logger.summary("lint", total)


if __name__ == "__main__":
    sys.exit(main())
