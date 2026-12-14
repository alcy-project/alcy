#!/usr/bin/env python3

# Copyright 2026 The Alcy Project Authors
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""The scaffold docs match the templates the compiler writes.

`alcy new` renders the manifest from `src/pipeline/templates/package.toml`,
and the guide shows the same bytes. This check reads both and refuses a
drift the reader would have to notice by hand.
"""

import re
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]


def main() -> int:
    template = (
        (REPO_ROOT / "src/pipeline/templates/package.toml")
        .read_text(encoding="utf-8")
        .replace("{{NAME}}", "my-lib")
    )
    guide = (REPO_ROOT / "docs/tools/new.md").read_text(encoding="utf-8")
    match = re.search(r"```toml\n(.*?)```", guide, re.S)
    if match is None:
        print("docs/tools/new.md has no toml block", file=sys.stderr)
        return 1
    shown = match.group(1)
    if shown != template:
        print(
            "docs/tools/new.md shows a scaffold that does not match "
            "src/pipeline/templates/package.toml",
            file=sys.stderr,
        )
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
