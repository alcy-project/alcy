#!/usr/bin/env python3

# Copyright 2026 The Alcy Project Authors
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""Every source file the tree carries stays pure ASCII.

The scan walks the source roots the way the lint's whole-tree pass
does, and covers the fuzz targets too: they sit outside the
compilation database, so the lint skips them, while a byte a terminal
cannot name garbles a diagnostic wherever the file that holds it ends
up read.
"""

import sys

from utils.ascii import check_ascii_only
from utils.paths import project_root_dir, project_source_dirs
from utils.source import source_extensions


def main() -> int:
    files: list[str] = []
    for d in project_source_dirs:
        for f in d.rglob("*"):
            if f.is_file() and f.suffix in source_extensions:
                files.append(str(f.relative_to(project_root_dir)))
    if check_ascii_only(sorted(files)):
        return 0
    return 1


if __name__ == "__main__":
    sys.exit(main())
