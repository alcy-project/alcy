#!/usr/bin/env python3

# Copyright 2026 The Alcy Project Authors
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""Check the toolchain standard library with its own tests.

Every package under `std/` holds `#[test] fn`s beside the definitions
they cover, and `alcy test` runs them. This check asks each
package for the tests it names and then for its verdict:

  - a package names at least one test, because a package that runs
    nothing would pass here while checking nothing;
  - `--list` and the run agree on how many tests the package has;
  - the run exits 0 and reports no failure.

The names come from `--list --json` rather than from a second reading of
the sources, so the count is what the compiler discovered rather than what
a grep believes it would, and the counts of a run come from the document
it writes rather than from the sentences it prints for a reader.

The project runs from a copy under the repository's `out/`: the packages
import their siblings by path, so the whole tree is staged at once and
everything the compiler leaves behind stays in one removable directory.

On Linux the check runs the project a second time with `--freestanding`,
where every package has to build for the kernel-only link and pass its
tests without the C runtime in reach. The hosted-only packages named in
HOSTED_ONLY cannot survive that link by design, so they are built with
`alcy test --freestanding --no-run` instead: the gates close over their
hosted code and the kernel-only link must still hold.
"""

import argparse
import concurrent.futures
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

from utils import fresh, log, timing
from utils.env import run_environment
from utils.paths import project_root_dir

STD_DIR = project_root_dir / "std"

# The packages that name no test, each with the reason it names none.
# Every other member of the project has to name at least one, so a package
# that runs nothing cannot pass here by saying nothing: adding a name to
# one of these means adding the test that covers it, and a new package
# means joining this list on purpose.
UNTESTED = {
    "arch": "declares no items yet",
    "atomic": "declares no items yet",
    "network": "declares no items yet",
    "simd": "declares no items yet",
    "sync": "declares no items yet",
    "thread": "declares no items yet",
    # The spawn surface is gated to the unix targets, so the package
    # reads as empty wherever those gates close: the entries above name
    # packages that are empty everywhere, this one only there.
    "process": "the spawn surface is gated to the unix targets",
    # The mapping surface exercises real kernel calls against real
    # files, which the mmap and file-sync acceptance cases drive end
    # to end.
    "mmap": "the mapping surface is covered by the file cases",
}

# The packages whose libc calls are the point: hosted-only code that a
# kernel-only link cannot carry. On the freestanding pass they are checked
# with `alcy check` instead of run.
HOSTED_ONLY = {
    "thread": "spawns with pthread_create(3)",
    "sync": "locks with pthread mutexes and semaphores",
    "process": "spawns with posix_spawn(3)",
}


def staged_std() -> Path:
    """A copy of the whole std tree under the repository's out/.

    The packages import their siblings by path, so one package cannot be
    staged alone. Running the project from this copy keeps the compiler's
    own output placement, which then lands under out/ as well.
    """
    target = project_root_dir / "out" / "std"
    if target.exists():
        shutil.rmtree(target)
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copytree(STD_DIR, target)
    return target


def packages(root: Path):
    """Every package of the project, in the order the directory lists them."""
    return sorted(path.parent for path in root.glob("*/alcy.toml"))


def read_stream(result):
    """One invocation output as the failure report shows it."""
    return (result.stdout + result.stderr).strip()


def invoke(alcy, command, package, *options):
    """Run `alcy <command>` on one package and read the document it wrote."""
    temp = project_root_dir / "out" / "tmp"
    temp.mkdir(parents=True, exist_ok=True)
    env = run_environment(
        {
            "ALCY_STD_TEST_ENV": "alcy-std-test-value",
            "TMPDIR": str(temp),
            "TMP": str(temp),
            "TEMP": str(temp),
        }
    )
    tried = subprocess.run(
        [str(alcy), command, *options, "--json", str(package)],
        env=env,
        capture_output=True,
        text=True,
    )
    try:
        return tried, json.loads(tried.stdout)
    except json.JSONDecodeError:
        return tried, None


def stats_of(document):
    """The figures a document reports, or an empty mapping when it has none."""
    figures = (document or {}).get("stats")
    return figures if isinstance(figures, dict) else {}


def check_hosted_only(alcy, package):
    """A hosted-only package under the kernel-only link: build it, run nothing.

    The package's API is gated out at `freestanding`, so there is no
    test to run; a clean `--freestanding` build proves the gates close
    over the hosted code paths and the kernel-only link stays intact.
    """
    built = subprocess.run(
        [str(alcy), "test", "--freestanding", "--no-run", str(package)],
        capture_output=True,
        text=True,
    )
    if built.returncode != 0:
        return (package, 0, None, "the kernel-only build failed\n" + read_stream(built))
    return (package, 0, ["hosted-only: " + HOSTED_ONLY[package.name]], None)


def check_package(alcy, package, freestanding=False):
    options = ("--freestanding",) if freestanding else ()
    listed, document = invoke(alcy, "test", package, *options, "--list")
    if listed.returncode != 0 or document is None:
        return (package, 0, None, "listing the tests failed\n" + read_stream(listed))
    names = document.get("test_labels") or []
    if not names:
        reason = UNTESTED.get(package.name)
        if reason is None:
            return (
                package,
                0,
                None,
                "names no test; the `#[test] fn`s of a package's modules are what "
                "this check runs, and a package with nothing to run belongs in "
                "UNTESTED with the reason it has nothing",
            )
        return (package, 0, [reason], None)
    ran, document = invoke(alcy, "test", package, *options)
    output = read_stream(ran)
    if document is None:
        return (package, 0, None, "the run wrote no result\n" + output)
    figures = stats_of(document)
    verdict = figures.get("tests")
    failed = figures.get("test_failures")
    if verdict != len(names):
        return (
            package,
            0,
            None,
            f"listed {len(names)} tests but reported {verdict}:\n{output}",
        )
    if ran.returncode != 0 or failed:
        return (
            package,
            0,
            None,
            f"the run exited {ran.returncode} with {failed} failures:\n{output}",
        )
    return (package, len(names), names, None)


def main():
    sys.stdout.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(description="Run the stdlib tests.")
    parser.add_argument(
        "--build-subdir",
        default="build",
        help="Subdirectory inside out/ holding the alcy binary",
    )
    parser.add_argument(
        "--package",
        action="append",
        default=[],
        help="Package name to run (default: every member of the project)",
    )
    parser.add_argument(
        "--jobs",
        type=int,
        default=0,
        help="Packages to run concurrently (default: the core count)",
    )
    fresh.add_no_build(parser)
    log.add_verbose(parser)
    timing.add_argument(parser)
    args = parser.parse_args()
    timing.configure(args.timings)

    if not args.no_build:
        fresh.ensure_fresh(args.build_subdir, "alcy")
    alcy = fresh.binary_path(args.build_subdir, "alcy")

    selected = packages(staged_std())
    if args.package:
        wanted = set(args.package)
        selected = [path for path in selected if path.name in wanted]
        missing = wanted - {path.name for path in selected}
        if missing:
            sys.exit("no such package: " + ", ".join(sorted(missing)))

    jobs = args.jobs or min(8, os.cpu_count() or 1)
    passes = [False]
    # The kernel-only link keeps its project coverage where it can run: on
    # Linux ELF the toolchain can start the test process, so the project
    # runs a second time with `--freestanding`. The hosted-only packages
    # are checked, not run, there.
    if sys.platform.startswith("linux"):
        passes.append(True)

    failures = 0
    total = 0
    passed_packages = 0
    for freestanding in passes:
        timing.mark("freestanding setup" if freestanding else "setup")
        results = run_packages(alcy, selected, jobs, freestanding=freestanding)
        timing.mark("freestanding run" if freestanding else "run")

        logger = log.Logger(args.verbose)
        label = "freestanding: " if freestanding else ""
        for package, count, names, problem in results:
            if problem is not None:
                logger.case(label + package.name, False, problem)
                continue
            # A package that names no test passes by declaring why, so the
            # reason rides the line the verbose report shows.
            logger.case(
                f"{label}{package.name}: no test, and {names[0]}"
                if count == 0
                else f"{label}{package.name}: {count} tests",
                True,
            )
            if not freestanding:
                total += count
        failures += logger.failed
        passed_packages += logger.passed
    # The project's summary counts the tests the packages carry, not the
    # packages the check ran, so the line keeps its old shape.
    print(
        f"stdlib tests: {total} tests passed"
        if failures == 0
        else f"stdlib tests: {passed_packages} packages passed, with failures"
    )
    return 1 if failures else 0


def check_one(alcy, package, freestanding):
    if freestanding and package.name in HOSTED_ONLY:
        return check_hosted_only(alcy, package)
    return check_package(alcy, package, freestanding=freestanding)


def run_packages(alcy, selected, jobs: int, freestanding=False):
    """Checks every package and returns the verdicts, before printing."""

    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        futures = [
            pool.submit(check_one, alcy, path, freestanding) for path in selected
        ]
        return [future.result() for future in futures]


if __name__ == "__main__":
    sys.exit(main())
