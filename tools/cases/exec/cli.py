#!/usr/bin/env python3

# Copyright 2026 The Alcy Project Authors
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""The `[cli]` step: ask alcy for a verdict and read what it says.

`cwd` in a case names a directory below the staged case root to run in.
A case that sets it gets exactly the arguments it lists: the implicit
positional is not appended, which is what pins `alcy fmt` with no file
argument to a directory it can discover on its own."""

from __future__ import annotations

import subprocess
from pathlib import Path

from cases.config import Case


def run(alcy: Path, case: Case, work: Path, env: dict[str, str]) -> tuple[bool, str]:
    step = case.cli
    if step is None:
        return True, ""
    cwd = work
    if step.cwd:
        cwd = (work / step.cwd).resolve()
        if cwd != work and work not in cwd.parents:
            return False, f"cwd {step.cwd!r} leaves the case directory"
        if not cwd.is_dir():
            return False, f"cwd {step.cwd!r} is not a directory in the case"
        argv = [str(alcy), step.subcommand, *step.args]
    elif (work / "alcy.toml").is_file():
        argv = [str(alcy), step.subcommand, *step.args, "."]
    elif (work / "main.al").is_file():
        if step.subcommand == "compile":
            # compile takes a source file positional; a package manifest
            # would change the command's meaning.
            argv = [str(alcy), step.subcommand, *step.args, "main.al"]
        else:
            # A case with only main.al is a one-module package: the probe
            # manifest names it the way [modules] spells it, so every verb
            # reads real module spelling instead of a standalone file.
            manifest = (
                '[package]\nname = "case"\nversion = "0.1.0"\n'
                'license = ""\n\n[modules]\ninclude = ["main"]\n\n'
                '[dependencies]\n"alcy/std/*" = {}\n\n'
                '[[bin]]\nname = "case"\npath = "main.al"\n'
            )
            (work / "alcy.toml").write_text(manifest, encoding="utf-8")
            argv = [str(alcy), step.subcommand, *step.args, "."]
    else:
        return False, "no alcy.toml or main.al found"

    run_env = dict(env)
    run_env.update(step.env)
    proc = subprocess.run(
        argv,
        capture_output=True,
        text=True,
        encoding="utf-8",
        cwd=cwd,
        env=run_env,
    )
    output = proc.stdout + proc.stderr
    problems = []
    want = step.expect.exit if step.expect else 0
    if want == "non-zero":
        if proc.returncode == 0:
            problems.append("exit: got 0, want non-zero")
    elif proc.returncode != want:
        problems.append(f"exit: got {proc.returncode}, want {want}")
    if step.expect is not None:
        for needle in step.expect.contains:
            if needle not in output:
                problems.append(f"missing output: {needle!r}")
        for needle in step.expect.not_contains:
            if needle in output:
                problems.append(f"unexpected output: {needle!r}")
        for needle in step.expect.stderr_contains:
            if needle not in proc.stderr:
                problems.append(f"missing stderr: {needle!r}")
    detail = "; ".join(problems)
    if problems:
        detail += "\n--- output ---\n" + output
    return not problems, detail
