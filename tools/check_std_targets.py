#!/usr/bin/env python3

# Copyright 2026 The Alcy Project Authors
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""Check the standard library for every configuration the toolchain defaults to.

`alcy check --all-targets` runs the frontend - resolution, types,
borrowing - once per default target rather than once for the host. The
standard library is the package every program compiles, so it is held
to the whole matrix: a configuration that only a Windows or an ARM
Linux user would hit has to fail here, not on their machine.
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
        [str(alcy), "check", "--all-targets", str(project_root_dir / "lib" / "std")],
    )
    return result.returncode


if __name__ == "__main__":
    sys.exit(main())
