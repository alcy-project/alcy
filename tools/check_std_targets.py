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

from utils import fresh
from utils.paths import project_root_dir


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
        [str(alcy), "check", "--all-targets", str(project_root_dir / "lib" / "std")],
    )
    return result.returncode


if __name__ == "__main__":
    sys.exit(main())
