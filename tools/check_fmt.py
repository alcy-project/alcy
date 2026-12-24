#!/usr/bin/env python3

# Copyright 2026 The Alcy Project Authors
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""Two questions about the formatter, asked of every source in the tree.

The first is the check a formatter owes its tree: every .al file is
already in its canonical layout, so a diff after alcy fmt is a review
decision rather than a formatting accident. alcy fmt --check answers
it, and one run covers many files.

The second is the property the formatter is built around, asked of the
whole corpus rather than of a sample. Formatting formatted output
changes nothing, and the compiler's verdict about a file survives its
formatting: a formatter that broke either would turn a no-op run into a
review, or worse, a program that stopped checking. Idempotence is
asked with --check over the formatted copies, which is the same
comparison and names every file that fails it; the verdict is asked by
checking each file before and after only when formatting changed its
bytes, the only case in which the answer could differ.

The corpus is the one the grammar's differential check reads, so the
two halves of the tree agree about what a source file is.

With --fix the first answer is applied: files whose layout would change
are rewritten from the same formatting pass the check uses. The second
and third answers are still required before anything is written, so an
unstable formatter or one that changes a compiler verdict never edits
the tree.
"""

import argparse
import concurrent.futures
import os
import subprocess
import sys
import tempfile
from pathlib import Path

from utils import timing
from utils.env import run_environment
from utils.paths import project_root_dir

SOURCE_ROOTS = ["lib", "e2e", "samples", "benchmarks"]

# Files the tree holds unformatted on purpose: a fixture whose bytes a
# case reads, like the tab-indented package a no-argument fmt check is
# asked to name. The layout check skips them; the sweep still formats
# and reads them, so the formatter's own properties are asked of their
# bytes too.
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


def unformatted(alcy: Path, paths: list[Path]) -> list[str]:
    """The paths whose layout would change, in as few runs as possible.

    --check reports every file it was handed, so the corpus is asked in
    chunks rather than one file at a time.
    """
    names: list[str] = []
    for start in range(0, len(paths), CHUNK):
        chunk = paths[start : start + CHUNK]
        result = run(
            alcy,
            "fmt",
            "--check",
            *[flag for path in chunk for flag in ("--file", str(path))],
        )
        if result.returncode not in (0, FMT_NOT_CLEAN):
            print(result.stderr.decode("utf-8", "replace"), file=sys.stderr)
            sys.exit("error: alcy fmt --check failed on the corpus")
        names.extend(
            line
            for line in result.stderr.decode("utf-8", "replace").splitlines()
            if "needs formatting" in line
        )
    return names


def verdict(alcy: Path, path: Path) -> int:
    return run(alcy, "check", "--file", str(path)).returncode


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

    timing.mark("setup")

    # The layout check: the tree as it stands is what fmt would write,
    # beside the fixtures the tree holds unformatted on purpose.
    exempt = {project_root_dir / name for name in LAYOUT_FIXTURES}
    needs_formatting = unformatted(
        alcy, [path for path in corpus if path not in exempt]
    )
    timing.mark("layout")

    # The property sweep: format every file once, then ask --check of
    # the copies (idempotence) and the compiler of both sides (the
    # verdict). The copies mirror the tree so a failure names the file
    # the way the tree spells it. A file's work is its own three
    # compiler invocations, so the pool waits on subprocesses rather
    # than holding the interpreter, and the results are read in the
    # corpus order the files were handed out in.
    jobs = min(os.cpu_count() or 2, 8)

    def swept(path: Path):
        formatted = run(alcy, "fmt", "--stdin", stdin=path.read_bytes())
        if formatted.returncode != 0:
            sys.exit(
                f"error: alcy fmt failed on {path}\n"
                + formatted.stderr.decode("utf-8", "replace")
            )
        return formatted.stdout

    def checked(path: Path, copy: Path, text: bytes):
        # A format that wrote the same bytes cannot have changed what
        # the compiler says. Asking both sides then would be the same
        # question twice, and on a formatted tree that is every file.
        if text == path.read_bytes():
            return None
        return verdict(alcy, path), verdict(alcy, copy)

    moved = []
    verdict_changed = []
    with tempfile.TemporaryDirectory(prefix="alcy_fmt_sweep_") as tmp:
        mirror = Path(tmp)
        with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
            formatted = list(pool.map(swept, corpus))
        timing.mark("sweep")
        for path, text in zip(corpus, formatted, strict=True):
            copy = mirror / path.relative_to(project_root_dir)
            copy.parent.mkdir(parents=True, exist_ok=True)
            copy.write_bytes(text)
            if args.verbose:
                print(f"formatted {path.relative_to(project_root_dir)}")
        copies = [mirror / path.relative_to(project_root_dir) for path in corpus]
        moved = unformatted(alcy, copies)
        timing.mark("idempotence")
        with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
            verdicts = list(pool.map(checked, corpus, copies, formatted))
        timing.mark("verdict")
        for path, pair in zip(corpus, verdicts, strict=True):
            if pair is None:
                continue
            before, after = pair
            if before != after:
                verdict_changed.append(
                    f"{path.relative_to(project_root_dir)}: "
                    f"verdict {before} became {after}"
                )
            if args.verbose:
                print(f"checked {path.relative_to(project_root_dir)}")

    if args.fix and not moved and not verdict_changed:
        fixed = 0
        kept = []
        for path, text in zip(corpus, formatted, strict=True):
            if path in exempt:
                # The fixture is held unformatted on purpose; --fix is not
                # a licence to rewrite it.
                if text != path.read_bytes():
                    kept.append(path.relative_to(project_root_dir))
                continue
            if text != path.read_bytes():
                path.write_bytes(text)
                fixed += 1
        for path in kept:
            print(f"fmt: kept {path} (held unformatted on purpose)")
        if fixed:
            print(f"fmt: wrote the canonical layout to {fixed} source(s)")
            needs_formatting = []
        timing.mark("fix")

    failed = False
    if needs_formatting:
        print("\nthe tree is not formatted; alcy fmt writes these:")
        for line in needs_formatting:
            print(f"  - {line}")
        failed = True
    if moved:
        print("\nformatting is not idempotent; a second pass moves these:")
        for line in moved:
            print(f"  - {line}")
        failed = True
    if verdict_changed:
        print("\nformatting changed what the compiler says about these:")
        for line in verdict_changed:
            print(f"  - {line}")
        failed = True
    if failed:
        return 1
    print(f"fmt: {len(corpus)} sources formatted, idempotent, unchanged in verdict")
    return 0


if __name__ == "__main__":
    sys.exit(main())
