# Copyright 2026 The Alcy Project Authors
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""The ASCII scan over source files.

A byte outside ASCII never lands in a diagnostic the compiler prints or
a terminal the reader runs, so every source file the tree carries is
held to the one encoding. The scan reports the file, the position, and
the character it found, so a stray spelling is a fix rather than a
hunt.
"""

from utils.paths import project_root_dir


def check_ascii_only(files: list[str]) -> bool:
    """Ensure all target source files contain strictly ASCII characters."""
    passed = True
    for rel_path in files:
        filepath = project_root_dir / rel_path
        try:
            with open(filepath, encoding="ascii") as f:
                f.read()
        except UnicodeDecodeError:
            passed = False
            with open(filepath, encoding="utf-8", errors="replace") as f:
                for line_num, line in enumerate(f, start=1):
                    for col_num, char in enumerate(line, start=1):
                        if ord(char) > 127:
                            print(
                                f"Non-ASCII character error: "
                                f"{rel_path}:{line_num}:{col_num}: "
                                f"found '{char}' (U+{ord(char):04X}) in: {line.strip()}"
                            )
    return passed
