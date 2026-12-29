#!/usr/bin/env python3

# Copyright 2026 The Alcy Project Authors
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""Check the standard library for every configuration the toolchain defaults to.

`alcy check --all-targets` runs the frontend - resolution, types,
borrowing - once per default target rather than once for the host. The
standard library is the package every program compiles, so it is held
to the whole matrix: a configuration that only a Windows or an ARM
Linux user would hit has to fail here, not on their machine.

`alcy check` reads the library as the sources of its own package. A
program reads it through the staged prelude and lowers as a call graph
from an entry, which is a walk the package's own check does not take:
a body the package's check leaves alone can be one a caller's compile
refuses. The probe program under tools/std_probe names every package's
surface, and the compile per target - object only, no link, no run -
walks those paths through the same library the compiler embeds.
"""

import argparse
import re
import subprocess
import sys
import tempfile
from pathlib import Path

from utils import fresh
from utils.paths import project_root_dir

PROBE = "tools" / Path("std_probe") / "main.al"


def default_check_targets() -> list[str]:
    """The triples `alcy check --all-targets` walks, read from the table
    the compiler holds, so the probe and the check cannot drift."""
    source = (project_root_dir / "src" / "target" / "target.cc").read_text(
        encoding="utf-8"
    )
    table = re.search(r"DEFAULT_CHECK_TABLE\[\] = \{(.*?)\};", source, re.S)
    if table is None:
        raise RuntimeError("the default check table moved; read it afresh")
    return re.findall(r'"([^"]+)"', table.group(1))


def probe_compiles(alcy: Path, triple: str) -> bool:
    """Compiles the probe to an object for one target: the full frontend
    runs, and nothing past it needs a linker or a machine."""
    with tempfile.TemporaryDirectory() as work:
        done = subprocess.run(
            [
                str(alcy),
                "compile",
                str(project_root_dir / PROBE),
                f"--target={triple}",
                "--emit=object",
                "-o",
                str(Path(work) / "probe.o"),
            ],
            capture_output=True,
            text=True,
        )
    if done.returncode == 0:
        return True
    print(f"probe compile failed for {triple}:")
    if done.stdout:
        print(done.stdout)
    if done.stderr:
        print(done.stderr)
    return False


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--build-subdir",
        default="build",
        help="Subdirectory inside out/ holding the alcy binary",
    )
    fresh.add_no_build(parser)
    args = parser.parse_args()

    if not args.no_build:
        fresh.ensure_fresh(args.build_subdir, "alcy")
    alcy = fresh.binary_path(args.build_subdir, "alcy")
    result = subprocess.run(
        [str(alcy), "check", "--all-targets", str(project_root_dir / "std")],
    )
    if result.returncode != 0:
        return result.returncode

    targets = default_check_targets()
    for triple in targets:
        if not probe_compiles(alcy, triple):
            return 1
    print(f"probe: {len(targets)}/{len(targets)} targets compiled")
    return 0


if __name__ == "__main__":
    sys.exit(main())
