#!/usr/bin/env python3

# Copyright 2026 The Alcy Project Authors
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""Comparing a working tree with a base revision.

The performance gates all ask the same question: did this tree change
the cost of a program the base revision also measures? This module owns
the mechanics of that question - the worktree, the build, the allowance
file and the verdict - so a gate only names its rows and its numbers.

An accepted regression is recorded in the gate's TOML with the delta it
tolerates and the decision that accepted it. The entry is the record;
a gate that fails without one is the default.
"""

from __future__ import annotations

import shutil
import subprocess
import sys
import tomllib
from pathlib import Path

from utils.paths import project_root_dir as REPO_ROOT

GATE_DIR = REPO_ROOT / "out" / "check-perf"


def git(*args: str) -> str:
    """Runs git from the repository root, exiting the gate on error."""
    done = subprocess.run(["git", *args], cwd=REPO_ROOT, capture_output=True, text=True)
    if done.returncode != 0:
        print(f"git failed: {done.stderr.strip()}", file=sys.stderr)
        sys.exit(2)
    return done.stdout.strip()


def _git_ok(*args: str) -> str | None:
    """Runs git, returning its stdout or None instead of exiting."""
    done = subprocess.run(["git", *args], cwd=REPO_ROOT, capture_output=True, text=True)
    if done.returncode != 0:
        return None
    return done.stdout.strip()


def resolve_base(explicit: str) -> str | None:
    """The revision a gate compares HEAD against, or None to skip.

    An explicit --base naming HEAD is a mistake worth reporting. The
    default (the merge-base with main) resolves to HEAD itself on a
    clean main checkout, where there is nothing to compare; a missing
    main ref or a history too shallow to name a merge-base is the
    same answer, not an error a full check run should die on.
    """
    head = git("rev-parse", "HEAD")
    if explicit:
        base_ref = git("rev-parse", explicit)
        if base_ref == head:
            print(
                "the base revision is the working tree own commit; pass"
                " --base <ref> naming what to compare against (for example"
                " --base HEAD~5)",
                file=sys.stderr,
            )
            sys.exit(2)
        return base_ref
    for candidate in ("main", "origin/main"):
        if _git_ok("rev-parse", "--verify", "-q", f"{candidate}^{{commit}}") is None:
            continue
        merge_base = _git_ok("merge-base", "HEAD", candidate)
        if merge_base is None:
            continue
        return None if merge_base == head else merge_base
    return None


def build_tree(tree: Path) -> Path:
    """Builds the release compiler in the tree and returns its binary."""
    done = subprocess.run(
        [
            "uv",
            "run",
            "tools/build.py",
            "--mode=release",
            "--target=alcy",
            "--build-subdir=opt",
        ],
        cwd=tree,
    )
    binary = tree / "out" / "opt" / "alcy"
    if done.returncode != 0 or not binary.is_file():
        print(
            f"the build in {tree} failed; the check cannot continue",
            file=sys.stderr,
        )
        sys.exit(2)
    return binary


def submodules_into(tree: Path) -> None:
    """Copies the checked-out submodule sources a build reads.

    The base worktree checks out a revision whose gitlinks may name
    commits no local checkout holds, and the sources live beside this
    tree; the build reads them in place.
    """
    for line in git("ls-files", "-s", "third_party").splitlines():
        meta, _, path = line.partition("\t")
        fields = meta.split()
        if not fields or fields[0] != "160000":
            continue
        source = REPO_ROOT / path
        if not source.is_dir():
            continue
        destination = tree / path
        destination.parent.mkdir(parents=True, exist_ok=True)
        if destination.exists():
            shutil.rmtree(destination)
        shutil.copytree(source, destination)


def prepare_base(base_ref: str, keep: bool, gate_dir: Path = GATE_DIR) -> Path:
    """Builds the base revision in a worktree and returns its binary.

    The binary is copied out of the worktree before the worktree goes:
    a removed worktree takes its build directory with it.
    """
    tree = gate_dir / "base"
    subprocess.run(
        ["git", "worktree", "remove", "--force", str(tree)],
        cwd=REPO_ROOT,
        capture_output=True,
    )
    shutil.rmtree(tree, ignore_errors=True)
    subprocess.run(["git", "worktree", "prune"], cwd=REPO_ROOT, capture_output=True)
    git("worktree", "add", "--detach", str(tree), base_ref)
    try:
        submodules_into(tree)
        binary = build_tree(tree)
        copied = gate_dir / "base-alcy"
        gate_dir.mkdir(parents=True, exist_ok=True)
        shutil.copy2(binary, copied)
    finally:
        if not keep:
            subprocess.run(
                ["git", "worktree", "remove", "--force", str(tree)],
                cwd=REPO_ROOT,
                capture_output=True,
            )
            shutil.rmtree(tree, ignore_errors=True)
            subprocess.run(
                ["git", "worktree", "prune"], cwd=REPO_ROOT, capture_output=True
            )
    return copied


def load_allows(path: Path) -> dict[str, float]:
    """Per-row allowances a gate's TOML grants."""
    if not path.is_file():
        return {}
    with path.open("rb") as handle:
        data = tomllib.load(handle)
    return {
        entry["row"]: float(entry["max_delta_percent"])
        for entry in data.get("allow", [])
    }


def verdict(delta: float, limit: float, warn: float) -> tuple[str, bool]:
    """One row's status and whether it fails the gate."""
    if delta > limit:
        return f"FAIL (allow {limit:+.1f}%)", True
    if delta > warn:
        return "warn", False
    if delta < -warn:
        return "improved", False
    return "ok", False


def report_header() -> str:
    return f"{'row':32} {'base':>15} {'head':>15} {'delta':>9}  status"


def report_row(label: str, before: int, after: int, delta: float, status: str) -> str:
    return f"{label:32} {before:>15,} {after:>15,} {delta:>+8.2f}%  {status}"
