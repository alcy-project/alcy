#!/usr/bin/env python3

# Copyright 2026 The Alcy Project Authors
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""How a program is measured, shared by every performance gate.

The tools decide *what* to run: a generated compiler corpus, an e2e
program, a codegen case. This module decides *how*: retired instructions
from `perf stat`, the reduction across repetitions, and a plain program
run whose streams can be compared. Wall clock is deliberately absent;
it moves with the machine and a timing is a report rather than a gate.

A hybrid CPU prints one instruction line per PMU. The counts are summed,
so a supported and an unsupported half do not silently halve the number.
"""

from __future__ import annotations

import re
import shutil
import subprocess
from dataclasses import dataclass
from pathlib import Path

_INSTRUCTIONS = re.compile(r"^\s*([0-9]+)\s*,")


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
    """Retired instructions for one program run, reduced over `reps`.

    `perf` is a Linux tool; a gate that needs a count and cannot get one
    must say so rather than report a zero that reads as a perfect score.
    """
    if shutil.which("perf") is None:
        raise SystemExit("perf is not on PATH; instruction counts need it")
    counts = []
    for _ in range(reps):
        done = subprocess.run(
            ["perf", "stat", "-x,", "-e", "instructions", *argv],
            cwd=cwd,
            capture_output=True,
            text=True,
            errors="replace",
        )
        found = [
            int(match.group(1))
            for line in done.stderr.splitlines()
            if (match := _INSTRUCTIONS.match(line)) is not None
        ]
        if not found:
            raise SystemExit(
                f"perf reported no instructions for {argv!r}\n"
                f"perf exited {done.returncode}; stderr:\n{done.stderr.strip()}"
            )
        counts.append(sum(found))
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
