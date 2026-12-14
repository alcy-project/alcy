#!/usr/bin/env python3

# Copyright 2026 The Alcy Project Authors
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""Check the standard library for lint findings.

`alcy lint --deny-warnings` runs over the whole `lib/std` suite, so a
finding in the standard library fails here rather than shipping to
every program that imports it. The suite is clean today; the gate
exists for the rules added later: a new rule firing on std has to be
answered by fixing the source (or, where the finding is intended,
silencing that line), not by landing over the top of it.
"""

import argparse
import subprocess
import sys
from pathlib import Path

from utils.paths import project_root_dir


def alcy_binary(build_subdir: str) -> Path:
    binary = project_root_dir / "out" / build_subdir / "alcy"
    if not binary.is_file():
        binary = binary.with_suffix(".exe")
    return binary


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--build-subdir",
        default="build",
        help="Subdirectory inside out/ holding the alcy binary",
    )
    args = parser.parse_args()

    alcy = alcy_binary(args.build_subdir)
    if not alcy.is_file():
        print(
            f"error: alcy binary not found in out/{args.build_subdir}/", file=sys.stderr
        )
        return 1
    result = subprocess.run(
        [str(alcy), "lint", "--deny-warnings"],
        cwd=project_root_dir / "lib" / "std",
    )
    return result.returncode


if __name__ == "__main__":
    sys.exit(main())
