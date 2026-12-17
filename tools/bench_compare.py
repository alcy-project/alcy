#!/usr/bin/env python3

# Copyright 2026 The Alcy Project Authors
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""Compare two benchmark result files.

Lines up the two files by `benchmark_id` and prints one row per shared
case: a case whose records disagree on the work they measured (the
fields in `bench_common.COMPARABLE`) is skipped rather than lined up,
because their numbers are not a before and an after.

    uv run ./tools/bench_compare.py before.jsonl after.jsonl
"""

import argparse
import sys
from pathlib import Path

from bench_common import compare


def main() -> int:
    sys.stdout.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(description="Compare two benchmark result files.")
    parser.add_argument("before", help="Result file recorded earlier")
    parser.add_argument("after", help="Result file recorded now")
    args = parser.parse_args()
    return compare(Path(args.before), Path(args.after))


if __name__ == "__main__":
    sys.exit(main())
