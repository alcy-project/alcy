#!/usr/bin/env python3

# Copyright 2026 The Alcy Project Authors
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""How a program is measured, shared by every performance gate.

The tools decide *what* to run: a generated compiler corpus, an e2e
program, a codegen case. This module decides *how*: executed instructions
from callgrind, the reduction across repetitions, and a plain program
run whose streams can be compared. Wall clock is deliberately absent;
it moves with the machine and a timing is a report rather than a gate.

callgrind counts on every machine, with no PMU to be present, and the
count it reports does not move between runs, so the gate repeats exactly
rather than within noise.
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
import tempfile
from dataclasses import dataclass
from pathlib import Path

_COLLECTED = re.compile(r"Collected\s*:\s*([\d,]+)")


@dataclass(frozen=True)
class ProgramRun:
    """One execution of a built program."""

    exit: int
    stdout: str
    stderr: str

    @property
    def returncode(self) -> int:
        """The name a process expectation reads."""
        return self.exit


def run_program(
    argv: list[str],
    *,
    cwd: Path,
    input_text: str = "",
    timeout: float | None = None,
) -> ProgramRun:
    """Runs a program and returns its streams and exit status."""
    done = subprocess.run(
        argv,
        cwd=cwd,
        input=input_text,
        capture_output=True,
        text=True,
        errors="replace",
        timeout=timeout,
    )
    return ProgramRun(done.returncode, done.stdout, done.stderr)


def instructions(
    argv: list[str], *, cwd: Path, reps: int = 1, reduce: str = "min"
) -> int:
    """Instructions for one program run, reduced over `reps`.

    callgrind reports the number of instructions executed; a gate that
    needs a count and cannot get one must say so rather than report a
    zero that reads as a perfect score.
    """
    if shutil.which("valgrind") is None:
        raise SystemExit(
            "valgrind is not on PATH; instruction counts need callgrind "
            "(it ships in the valgrind package)"
        )
    counts = []
    for _ in range(reps):
        with tempfile.NamedTemporaryFile(
            prefix="alcy-callgrind-", suffix=".out", delete=False
        ) as handle:
            out_path = handle.name
        try:
            done = subprocess.run(
                [
                    "valgrind",
                    "--tool=callgrind",
                    "--cache-sim=no",
                    "--branch-sim=no",
                    f"--callgrind-out-file={out_path}",
                    *argv,
                ],
                cwd=cwd,
                capture_output=True,
                text=True,
                errors="replace",
                timeout=1800,
            )
        finally:
            try:
                os.unlink(out_path)
            except OSError:
                pass
        found = _COLLECTED.search(done.stderr)
        if found is None:
            raise SystemExit(
                f"callgrind reported no instruction count for {argv!r}\n"
                f"valgrind exited {done.returncode}; stderr:\n{done.stderr.strip()}"
            )
        counts.append(int(found.group(1).replace(",", "")))
    return min(counts) if reduce == "min" else sorted(counts)[len(counts) // 2]


def compare_runs(before: ProgramRun, after: ProgramRun) -> list[str]:
    """Differences between two executions, empty when they agree."""
    problems = []
    if before.exit != after.exit:
        problems.append(f"exit: {before.exit} vs {after.exit}")
    if before.stdout != after.stdout:
        problems.append("stdout differs")
    if before.stderr != after.stderr:
        problems.append("stderr differs")
    return problems
