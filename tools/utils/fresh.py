#!/usr/bin/env python3

# Copyright 2026 The Alcy Project Authors
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""Keep out/<build-subdir> fresh before a tool reads from it.

Tools that read binaries from out/ cannot assume the caller built
first: run alone, they would test a stale binary and report it as
current. So each tool asks ninja to bring the directory up to date
before it reads anything from it. A no-op costs milliseconds, and
ninja alone is safe to invoke because the directory's recorded build
arguments stay untouched; only gn decides what the arguments are.
A directory that was never configured is an error, not a silent pass:
this module never runs gn.
"""

import argparse
import subprocess
import sys
from pathlib import Path

from utils.paths import project_root_dir


def add_no_build(parser: argparse.ArgumentParser) -> None:
    """Adds --no-build: use out/<subdir> as it stands, without rebuilding."""
    parser.add_argument(
        "--no-build",
        action="store_true",
        help="use the binaries in out/<subdir> as they are, "
        "without rebuilding them first",
    )


def ensure_fresh(build_subdir: str, *targets: str) -> None:
    """Brings out/<build-subdir> up to date, or exits.

    Exits with a message rather than raising: callers are command-line
    tools whose only error channel is the process's exit status. A
    directory with nothing to do costs two ninja starts and prints
    nothing; a directory with work to do streams ninja's output, so a
    long rebuild is never a silent wait.
    """
    build_dir = project_root_dir / "out" / build_subdir
    if not (build_dir / "build.ninja").is_file():
        sys.exit(
            f"error: out/{build_subdir} is not configured; "
            f"run tools/build.py --build-subdir={build_subdir} first"
        )
    try:
        probe = subprocess.run(
            ["ninja", "-C", str(build_dir), "-n", *targets],
            cwd=project_root_dir,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            text=True,
        )
        if probe.returncode != 0:
            sys.exit(f"error: ninja could not plan a build in out/{build_subdir}")
        if not probe.stdout.strip():
            return
        result = subprocess.run(["ninja", "-C", str(build_dir), *targets])
    except FileNotFoundError:
        sys.exit("error: ninja was not found on PATH; it builds out/ directories")
    if result.returncode != 0:
        named = " ".join(targets) if targets else "the default targets"
        sys.exit(f"error: building {named} in out/{build_subdir} failed")


def binary_path(build_subdir: str, name: str) -> Path:
    """The path of `name` in out/<build-subdir>, or exits."""
    candidate = project_root_dir / "out" / build_subdir / name
    if not candidate.is_file():
        candidate = candidate.with_suffix(".exe")
    if not candidate.is_file():
        sys.exit(
            f"error: {name} not found in out/{build_subdir}; "
            f"run tools/build.py --build-subdir={build_subdir} first "
            f"(or drop --no-build to build it here)"
        )
    return candidate
