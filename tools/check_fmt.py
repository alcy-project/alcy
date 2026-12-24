#!/usr/bin/env python3

# Copyright 2026 The Alcy Project Authors
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""Whether the tree is written in the current alcy fmt's layout.

One question, asked of every source in the tree: would `alcy fmt`
leave this file as it stands? The formatter itself is tested against
its own properties (idempotence, diagnostics, error tolerance) by the
unit tests and the fuzz target; whether the tree is canonical is this
tool's only question, and the CI gate asks it.

With --fix the answer is applied: files whose layout would change are
rewritten from the same pass the check uses. Rewriting is the whole
risk, so the writes go through a temporary file and a rename, and the
fixtures the tree holds unformatted on purpose are never rewritten.
fmt's own correctness is not verified here; a broken formatter writes
broken bytes, and catching that is the formatter's tests' job, not this
gate's.
"""

import argparse
import concurrent.futures
import os
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import NoReturn

from utils import timing
from utils.env import run_environment
from utils.paths import project_root_dir

SOURCE_ROOTS = ["lib", "e2e", "samples", "benchmarks"]

# Files the tree holds unformatted on purpose: a fixture whose bytes a
# case reads, like the tab-indented package a no-argument fmt check is
# asked to name. The layout check skips them, and --fix never rewrites
# them.
LAYOUT_FIXTURES = [
    "e2e/cases/ok-fmt-no-args/main.al",
]

# One command line per this many paths: the corpus is a few hundred
# files, and a command line carries only so much of it at once.
CHUNK = 64

FMT_NOT_CLEAN = 8


def alcy_binary(build_subdir: str) -> Path:
    alcy = project_root_dir / "out" / build_subdir / "alcy"
    if not alcy.is_file():
        alcy = alcy.with_suffix(".exe")
    return alcy


def sources() -> list[Path]:
    return sorted(
        path
        for root in SOURCE_ROOTS
        for path in (project_root_dir / root).rglob("*.al")
    )


def run(
    alcy: Path, *args: str, stdin: bytes | None = None
) -> subprocess.CompletedProcess:
    return subprocess.run(
        [str(alcy), *args],
        capture_output=True,
        input=stdin,
        env=run_environment(),
    )


def die(message: str) -> NoReturn:
    sys.exit(f"error: {message}")


def layout_chunk(alcy: Path, chunk: list[Path]) -> tuple[int, bytes, list[str]]:
    result = run(
        alcy,
        "fmt",
        "--check",
        *[flag for path in chunk for flag in ("--file", str(path))],
    )
    lines = [
        line
        for line in result.stderr.decode("utf-8", "replace").splitlines()
        if "needs formatting" in line
    ]
    return result.returncode, result.stderr, lines


def unformatted(alcy: Path, paths: list[Path], jobs: int) -> list[str]:
    """The report lines for the sources whose layout would change.

    --check reports every file it was handed, so the corpus is asked in
    chunks rather than one file at a time, and the chunks run in
    parallel.
    """
    chunks = [paths[start : start + CHUNK] for start in range(0, len(paths), CHUNK)]
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        results = list(pool.map(lambda chunk: layout_chunk(alcy, chunk), chunks))
    bad = [stderr for code, stderr, _ in results if code not in (0, FMT_NOT_CLEAN)]
    if bad:
        for stderr in bad:
            print(stderr.decode("utf-8", "replace"), file=sys.stderr)
        die("alcy fmt --check failed on the corpus")
    return [line for _, _, lines in results for line in lines]


def needs_formatting_lines(lines: list[str]) -> list[Path]:
    """The paths named by `error: <path> needs formatting` lines."""
    paths = []
    for line in lines:
        target, sep, _ = line.partition(" needs formatting")
        if not sep:
            continue
        target = target.removeprefix("error: ").strip().strip("`")
        if target:
            paths.append(Path(target))
    return paths


def atomic_write(path: Path, data: bytes) -> None:
    fd, tmp = tempfile.mkstemp(prefix=f".{path.name}.", dir=path.parent)
    try:
        with os.fdopen(fd, "wb") as handle:
            handle.write(data)
        try:
            os.chmod(tmp, path.stat().st_mode & 0o7777)
        except OSError:
            pass
        os.replace(tmp, path)
    except BaseException:
        try:
            os.unlink(tmp)
        except OSError:
            pass
        raise


def fix(alcy: Path, targets: list[Path], exempt: set[Path]) -> tuple[int, int]:
    """Rewrites the offenders the layout check named. Never touches the
    held fixtures."""
    fixed = 0
    kept = 0
    for path in targets:
        if path in exempt:
            kept += 1
            continue
        result = run(alcy, "fmt", "--stdin", stdin=path.read_bytes())
        if result.returncode != 0:
            die(
                f"alcy fmt failed on {path}\n"
                + result.stderr.decode("utf-8", "replace")
            )
        if result.stdout != path.read_bytes():
            atomic_write(path, result.stdout)
            fixed += 1
    return fixed, kept


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Check the formatter over every source in the tree."
    )
    parser.add_argument(
        "--build-subdir",
        default="build",
        help="Subdirectory inside out/ holding the alcy binary",
    )
    parser.add_argument(
        "--verbose",
        action="store_true",
        help="Name every file as it is checked, not only the failures",
    )
    parser.add_argument(
        "--fix",
        action="store_true",
        help="Write the canonical layout to the sources that would change",
    )
    timing.add_argument(parser)
    args = parser.parse_args()
    timing.configure(args.timings)

    alcy = alcy_binary(args.build_subdir)
    if not alcy.is_file():
        print(f"alcy binary not found in out/{args.build_subdir}/")
        return 1
    corpus = sources()
    if not corpus:
        print("no sources found under " + ", ".join(SOURCE_ROOTS))
        return 1
    jobs = min(os.cpu_count() or 2, 8)

    timing.mark("setup")

    # The layout check: the tree as it stands is what fmt would write,
    # beside the fixtures the tree holds unformatted on purpose.
    exempt = {project_root_dir / name for name in LAYOUT_FIXTURES}
    targets = [path for path in corpus if path not in exempt]
    if args.verbose:
        for path in targets:
            print(f"checking {path.relative_to(project_root_dir)}")
    lines = unformatted(alcy, targets, jobs)
    timing.mark("layout")

    if args.fix and lines:
        offenders = needs_formatting_lines(lines)
        fixed, kept = fix(alcy, offenders, exempt)
        if kept:
            print(f"fmt: kept {kept} file(s) held unformatted on purpose")
        if fixed:
            print(f"fmt: wrote the canonical layout to {fixed} source(s)")
        # Re-ask the question rather than trust the parse of the error
        # lines: the run is only clean if a fresh check says so.
        lines = unformatted(alcy, targets, jobs)
        timing.mark("fix")

    if lines:
        print("\nthe tree is not formatted; alcy fmt writes these:")
        for line in lines:
            print(f"  - {line}")
        return 1
    print(f"fmt: {len(corpus)} sources in canonical layout")
    return 0


if __name__ == "__main__":
    sys.exit(main())
