# Copyright 2026 The Alcy Project Authors
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""Fixed-layout tables for the report tools.

The gates print their findings as plain aligned columns: a label on the
left, numbers to the right, a status on the end. Column widths come from
the widest cell in the column, not from a fixed guess, so a long entry
stretches its own column instead of pushing every following column out
of alignment.
"""

from __future__ import annotations


def render(
    header: list[str], rows: list[list[str]], aligns: str, gap: str = "  "
) -> str:
    """Renders an aligned table as a single string ending in a newline.

    `aligns` is one letter per column: `l` left-aligned, `r`
    right-aligned. The lines have no trailing whitespace.
    """
    if len(aligns) != len(header):
        raise ValueError(f"aligns has {len(aligns)} entries for {len(header)} columns")
    all_rows = [header, *rows]
    for row in all_rows:
        if len(row) != len(header):
            raise ValueError(f"row has {len(row)} cells, expected {len(header)}")
    widths = [max(len(row[i]) for row in all_rows) for i in range(len(header))]
    lines = []
    for row in all_rows:
        cells = []
        for i, cell in enumerate(row):
            pad = widths[i] - len(cell)
            if aligns[i] == "l":
                cells.append(cell + " " * pad)
            elif aligns[i] == "r":
                cells.append(" " * pad + cell)
            else:
                raise ValueError(f"unknown alignment {aligns[i]!r}")
        lines.append(gap.join(cells).rstrip())
    return "\n".join(lines) + "\n"


def print_table(
    header: list[str], rows: list[list[str]], aligns: str, gap: str = "  "
) -> None:
    print(render(header, rows, aligns, gap), end="")
