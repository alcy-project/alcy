#!/usr/bin/env python3

# Copyright 2026 The Alcy Project Authors
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""Generates the Unicode tables the compiler and the standard library link.

Reads the vendored UCD under third_party/unicode (see tools/fetch_unicode.py)
and writes the same tables twice:

  * a C++ header fragment for the compiler (binaries into $target_gen_dir),
    from --inc-out DIR
  * an .al module for the standard library (lib/std/unicode/tables.al),
    from --al-out (default; --check verifies it is current instead)

Never fetches anything; the vendored files are the input of record.
"""

import argparse
import hashlib
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
UCD = ROOT / "third_party" / "unicode"
AL_OUT = ROOT / "lib" / "std" / "unicode" / "tables.al"

VERSION = "18.0.0"
SENTINEL = 0xFFFFFFFF  # "no second scalar" in the canonical table


def verify_vendored():
    """Every vendored file must match the hash fetch_unicode.py pins."""
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    from fetch_unicode import FILES, LICENSE_SHA256

    for name, (_remote, expected) in FILES.items():
        actual = hashlib.sha256((UCD / name).read_bytes()).hexdigest()
        if actual != expected:
            sys.exit(
                f"third_party/unicode/{name} does not match the pin in "
                f"tools/fetch_unicode.py (run tools/fetch_unicode.py to repair)"
            )
    actual = hashlib.sha256((UCD / "LICENSE").read_bytes()).hexdigest()
    if actual != LICENSE_SHA256:
        sys.exit("third_party/unicode/LICENSE does not match the fetch_unicode.py pin")


def ucd_lines(name):
    return (UCD / name).read_text(encoding="utf-8").splitlines()


def prop_ranges(lines, prop):
    """(start, end) ranges with the given property (two-field lines)."""
    for line in lines:
        line = line.split("#", 1)[0].strip()
        if not line:
            continue
        parts = [p.strip() for p in line.split(";")]
        if len(parts) < 2 or parts[1] != prop:
            continue
        rng = parts[0]
        if ".." in rng:
            a, b = rng.split("..")
            yield int(a, 16), int(b, 16)
        else:
            yield int(rng, 16), int(rng, 16)


def collect_incb(lines):
    """InCB lines have three fields: 'cp ; InCB; Value'."""
    wanted = {"Linker": [], "Consonant": [], "Extend": []}
    for line in lines:
        line = line.split("#", 1)[0].strip()
        if not line:
            continue
        parts = [p.strip() for p in line.split(";")]
        if len(parts) == 3 and parts[1] == "InCB" and parts[2] in wanted:
            rng = parts[0]
            if ".." in rng:
                a, b = rng.split("..")
                wanted[parts[2]].append((int(a, 16), int(b, 16)))
            else:
                cp = int(rng, 16)
                wanted[parts[2]].append((cp, cp))
    return wanted


def load_unicode_data():
    lines = ucd_lines("UnicodeData.txt")
    ccc = []  # (cp, ccc) with ccc != 0, sorted by cp
    canon = []  # (cp, [scalars]) canonical decompositions
    compat = []  # (cp, [scalars]) compatibility decompositions
    for line in lines:
        parts = line.split(";")
        name = parts[1]
        if name.startswith("<") and ("First>" in name or "Last>" in name):
            continue  # CJK blocks: ccc 0, no decomposition
        cp = int(parts[0], 16)
        ccc_value = int(parts[3])
        if ccc_value != 0:
            ccc.append((cp, ccc_value))
        field = parts[5].strip()
        if not field:
            continue
        scalars = field.split()
        if scalars[0].startswith("<"):
            compat.append((cp, [int(s, 16) for s in scalars[1:]]))
        else:
            canon.append((cp, [int(s, 16) for s in scalars]))
    return ccc, canon, compat


def load_full_exclusions():
    """Code points whose canonical decompositions never compose back."""
    lines = ucd_lines("DerivedNormalizationProps.txt")
    excluded = set()
    for line in lines:
        body = line.split("#", 1)[0].strip()
        if not body:
            continue
        parts = [p.strip() for p in body.split(";")]
        if len(parts) < 2 or parts[1] != "Full_Composition_Exclusion":
            continue
        rng = parts[0]
        if ".." in rng:
            a, b = rng.split("..")
            excluded.update(range(int(a, 16), int(b, 16) + 1))
        else:
            excluded.add(int(rng, 16))
    return excluded


def composition_pairs(canon, exclusions):
    """(a, b) -> composed scalar, for canonical 2-scalar decompositions
    that are not composition exclusions."""
    pairs = []
    for cp, scalars in canon:
        if len(scalars) != 2:
            continue
        if cp in exclusions:
            continue
        pairs.append((scalars[0], scalars[1], cp))
    pairs.sort()
    return pairs


GCB_CLASSES = {
    "Other": 0,
    "Control": 1,
    "CR": 2,
    "LF": 3,
    "Extend": 4,
    "ZWJ": 5,
    "Regional_Indicator": 6,
    "Prepend": 7,
    "SpacingMark": 8,
    "L": 9,
    "V": 10,
    "T": 11,
    "LV": 12,
    "LVT": 13,
}
# UAX #31 excludes the zero-width join controls from identifiers even
# though Unicode's XID_Continue includes them (Cf).
EXCLUDED_IDENT = [(0x200C, 0x200D)]


def subtract_ranges(ranges, excluded):
    out = []
    for start, end in ranges:
        pieces = [(start, end)]
        for lo, hi in excluded:
            nxt = []
            for a, b in pieces:
                if b < lo or a > hi:
                    nxt.append((a, b))
                    continue
                if a < lo:
                    nxt.append((a, lo - 1))
                if b > hi:
                    nxt.append((hi + 1, b))
            pieces = nxt
        out.extend(pieces)
    out.sort()
    return out


def build_tables():
    props = ucd_lines("DerivedCoreProperties.txt")
    xid_start = list(prop_ranges(props, "XID_Start"))
    xid_continue = subtract_ranges(
        list(prop_ranges(props, "XID_Continue")), EXCLUDED_IDENT
    )
    incb = collect_incb(props)

    ccc, canon, compat = load_unicode_data()
    exclusions = load_full_exclusions()
    compose = composition_pairs(canon, exclusions)

    gcb = []
    for line in ucd_lines("GraphemeBreakProperty.txt"):
        body = line.split("#", 1)[0].strip()
        if not body:
            continue
        parts = [p.strip() for p in body.split(";")]
        if len(parts) != 2:
            continue
        cls = GCB_CLASSES[parts[1]]
        rng = parts[0]
        if ".." in rng:
            a, b = rng.split("..")
            gcb.append((int(a, 16), int(b, 16), cls))
        else:
            cp = int(rng, 16)
            gcb.append((cp, cp, cls))
    gcb.sort()

    ext_pict = []
    for line in ucd_lines("emoji-data.txt"):
        body = line.split("#", 1)[0].strip()
        if not body:
            continue
        parts = [p.strip() for p in body.split(";")]
        if len(parts) != 2 or parts[1] != "Extended_Pictographic":
            continue
        rng = parts[0]
        if ".." in rng:
            a, b = rng.split("..")
            ext_pict.append((int(a, 16), int(b, 16)))
        else:
            cp = int(rng, 16)
            ext_pict.append((cp, cp))
    ext_pict.sort()

    return {
        "xid_start": xid_start,
        "xid_continue": xid_continue,
        "ccc": ccc,
        "canon": canon,
        "compat": compat,
        "compose": compose,
        "gcb": gcb,
        "incb_linker": incb["Linker"],
        "incb_consonant": incb["Consonant"],
        "incb_extend": incb["Extend"],
        "ext_pict": ext_pict,
    }


def pack_compose_key(a, b):
    return (a << 42) | (b << 21)


def flatten_ranges(ranges):
    out = []
    for start, end in ranges:
        out.append(start)
        out.append(end)
    return out


def al_array(name, ty, values, doc):
    # One element per line, matching the layout alcy fmt produces.
    lines = [f"// {doc}"]
    lines.append(f"pub const {name}_LEN: usize := {len(values)}usize")
    lines.append(f"pub const {name}: [{ty}; {len(values)}] :=")
    lines.append("  [")
    for v in values:
        lines.append(f"    0x{v:x}{ty},")
    lines.append("  ]")
    return "\n".join(lines)


AL_HEADER = """// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Code generated by tools/gen_unicode_tables.py from Unicode 18.0.0.
// DO NOT EDIT. Regenerate with: uv run ./tools/gen_unicode_tables.py
//
// Data: Unicode Character Database, Unicode 18.0.0
// (Unicode License; see third_party/unicode/LICENSE).
//
// Tables used by the unicode package's lexer and normalization modules.
// They are public so the package's other modules can share one copy;
// they are not part of the package's public surface."""


def emit_al(tables):
    c = tables["canon"]
    canon_cp = [cp for cp, _ in c]
    canon_a = [d[0] for _, d in c]
    canon_b = [d[1] if len(d) > 1 else SENTINEL for _, d in c]

    compat = tables["compat"]
    compat_pool = []
    compat_cp, compat_off, compat_len = [], [], []
    for cp, scalars in compat:
        compat_cp.append(cp)
        compat_off.append(len(compat_pool))
        compat_len.append(len(scalars))
        compat_pool.extend(scalars)

    compose_key = [pack_compose_key(a, b) for a, b, _ in tables["compose"]]
    compose_out = [cp for _, _, cp in tables["compose"]]

    out = [AL_HEADER]
    out.append(
        al_array(
            "XID_START",
            "u32",
            flatten_ranges(tables["xid_start"]),
            "XID_Start as [start, end] ranges. Binary search.",
        )
    )
    out.append(
        al_array(
            "XID_CONTINUE",
            "u32",
            flatten_ranges(tables["xid_continue"]),
            "XID_Continue as [start, end] ranges. Binary search.",
        )
    )
    out.append(
        al_array(
            "CCC_CP",
            "u32",
            [cp for cp, _ in tables["ccc"]],
            "Non-zero combining classes, sorted by code point.",
        )
    )
    out.append(
        al_array(
            "CCC_VALUE",
            "u32",
            [v for _, v in tables["ccc"]],
            "The combining class of each code point in CCC_CP.",
        )
    )
    out.append(
        al_array(
            "CANON_CP", "u32", canon_cp, "Canonically decomposable code points, sorted."
        )
    )
    out.append(
        al_array(
            "CANON_A", "u32", canon_a, "First scalar of each decomposition in CANON_CP."
        )
    )
    out.append(
        al_array(
            "CANON_B", "u32", canon_b, "Second scalar; 0xffffffff marks a singleton."
        )
    )
    out.append(
        al_array(
            "COMPAT_CP",
            "u32",
            compat_cp,
            "Compatibility-decomposable code points, sorted.",
        )
    )
    out.append(
        al_array(
            "COMPAT_OFF",
            "u32",
            compat_off,
            "Index of each decomposition into COMPAT_POOL.",
        )
    )
    out.append(
        al_array(
            "COMPAT_LEN",
            "u32",
            compat_len,
            "Length of each compatibility decomposition.",
        )
    )
    out.append(
        al_array(
            "COMPAT_POOL",
            "u32",
            compat_pool,
            "Scalar values of the compatibility decompositions.",
        )
    )
    out.append(
        al_array(
            "COMPOSE_KEY",
            "u64",
            compose_key,
            "(a<<42 | b<<21) for composable canonical pairs.",
        )
    )
    out.append(
        al_array(
            "COMPOSE_OUT",
            "u32",
            compose_out,
            "The composite scalar for each pair in COMPOSE_KEY.",
        )
    )
    out.append(
        al_array(
            "GCB_START",
            "u32",
            [r[0] for r in tables["gcb"]],
            "Grapheme_Cluster_Break range starts.",
        )
    )
    out.append(
        al_array(
            "GCB_END",
            "u32",
            [r[1] for r in tables["gcb"]],
            "Grapheme_Cluster_Break range ends.",
        )
    )
    out.append(
        al_array(
            "GCB_CLASS",
            "u32",
            [r[2] for r in tables["gcb"]],
            "GCB class (0 other; see source for the mapping).",
        )
    )
    incb = (
        [(a, b, 1) for a, b in tables["incb_linker"]]
        + [(a, b, 2) for a, b in tables["incb_consonant"]]
        + [(a, b, 3) for a, b in tables["incb_extend"]]
    )
    incb.sort()
    out.append(
        al_array(
            "INCB_START",
            "u32",
            [r[0] for r in incb],
            "Indic_Conjunct_Break range starts.",
        )
    )
    out.append(
        al_array(
            "INCB_END", "u32", [r[1] for r in incb], "Indic_Conjunct_Break range ends."
        )
    )
    out.append(
        al_array(
            "INCB_CLASS",
            "u32",
            [r[2] for r in incb],
            "Indic_Conjunct_Break: 1 linker, 2 consonant, 3 extend.",
        )
    )
    out.append(
        al_array(
            "EXTPICT_START",
            "u32",
            [r[0] for r in tables["ext_pict"]],
            "Extended_Pictographic range starts.",
        )
    )
    out.append(
        al_array(
            "EXTPICT_END",
            "u32",
            [r[1] for r in tables["ext_pict"]],
            "Extended_Pictographic range ends.",
        )
    )
    return "\n\n".join(out) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--al-out", type=Path, default=AL_OUT, help="where to write the .al tables"
    )
    parser.add_argument(
        "--inc-out",
        type=Path,
        default=None,
        help="where to write the C++ tables header",
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help="fail if the .al tables are not what this tool emits",
    )
    args = parser.parse_args()

    verify_vendored()
    tables = build_tables()

    if args.check:
        expected = emit_al(tables)
        actual = args.al_out.read_text(encoding="utf-8")
        if actual != expected:
            print(f"{args.al_out} is stale; run tools/gen_unicode_tables.py")
            return 1
        print(f"{args.al_out} is current")
        return 0

    if args.inc_out is not None:
        args.inc_out.parent.mkdir(parents=True, exist_ok=True)
        args.inc_out.write_text(emit_cpp(tables), encoding="utf-8")
        print(f"wrote {args.inc_out}")
    if args.al_out is not None and args.inc_out is None:
        args.al_out.parent.mkdir(parents=True, exist_ok=True)
        args.al_out.write_text(emit_al(tables), encoding="utf-8")
        print(f"wrote {args.al_out}")
    return 0


_CPLUSPLUS_IMPL = """
constexpr usize XID_START_PAIRS = sizeof(XID_START) / sizeof(XID_START[0]) / 2;
constexpr usize XID_CONTINUE_PAIRS =
    sizeof(XID_CONTINUE) / sizeof(XID_CONTINUE[0]) / 2;
constexpr usize CCC_SIZE = sizeof(CCC_CP) / sizeof(CCC_CP[0]);
constexpr usize CANON_SIZE = sizeof(CANON_CP) / sizeof(CANON_CP[0]);
constexpr usize COMPAT_SIZE = sizeof(COMPAT_CP) / sizeof(COMPAT_CP[0]);
constexpr usize COMPOSE_SIZE = sizeof(COMPOSE_KEY) / sizeof(COMPOSE_KEY[0]);
constexpr u32 NO_SCALAR = 0xFFFFFFFFu;

bool in_ranges(const u32* ranges, usize pairs, u32 scalar) {
  usize lo = 0, hi = pairs;
  while (lo < hi) {
    const usize mid = lo + (hi - lo) / 2;
    const u32 start = ranges[2 * mid];
    if (scalar < start) {
      hi = mid;
    } else if (scalar > ranges[2 * mid + 1]) {
      lo = mid + 1;
    } else {
      return true;
    }
  }
  return false;
}

}  // namespace
}  // namespace unicode::detail
namespace unicode::detail {

bool xid_start(u32 scalar) {
  return in_ranges(XID_START, XID_START_PAIRS, scalar);
}
bool xid_continue(u32 scalar) {
  return in_ranges(XID_CONTINUE, XID_CONTINUE_PAIRS, scalar);
}

u8 canonical_combining_class(u32 scalar) {
  usize lo = 0, hi = CCC_SIZE;
  while (lo < hi) {
    const usize mid = lo + (hi - lo) / 2;
    if (CCC_CP[mid] == scalar) return static_cast<u8>(CCC_VALUE[mid]);
    if (CCC_CP[mid] < scalar) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return 0;
}

usize canonical_decompose(u32 cp, u32 out[2]) {
  usize lo = 0, hi = CANON_SIZE;
  while (lo < hi) {
    const usize mid = lo + (hi - lo) / 2;
    if (CANON_CP[mid] == cp) {
      out[0] = CANON_A[mid];
      if (CANON_B[mid] == NO_SCALAR) return 1;
      out[1] = CANON_B[mid];
      return 2;
    }
    if (CANON_CP[mid] < cp) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return 0;
}

usize compat_decompose(u32 cp, u32* out, usize cap) {
  usize lo = 0, hi = COMPAT_SIZE;
  while (lo < hi) {
    const usize mid = lo + (hi - lo) / 2;
    if (COMPAT_CP[mid] == cp) {
      const u32 off = COMPAT_OFF[mid], len = COMPAT_LEN[mid];
      usize n = len < cap ? len : cap;
      for (u32 i = 0; i < n; ++i) out[i] = COMPAT_POOL[off + i];
      return len;
    }
    if (COMPAT_CP[mid] < cp) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return 0;
}

bool compose_pair(u32 a, u32 b, u32* out) {
  const u64 key = (static_cast<u64>(a) << 42) | (static_cast<u64>(b) << 21);
  usize lo = 0, hi = COMPOSE_SIZE;
  while (lo < hi) {
    const usize mid = lo + (hi - lo) / 2;
    const u64 entry = COMPOSE_KEY[mid];
    if (entry == key) {
      *out = COMPOSE_OUT[mid];
      return true;
    }
    if (entry < key) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return false;
}

}  // namespace unicode::detail
"""


def emit_cpp(tables):
    c = tables["canon"]
    canon_cp = [cp for cp, _ in c]
    canon_a = [d[0] for _, d in c]
    canon_b = [d[1] if len(d) > 1 else SENTINEL for _, d in c]

    compat = tables["compat"]
    compat_pool = []
    compat_cp, compat_off, compat_len = [], [], []
    for cp, scalars in compat:
        compat_cp.append(cp)
        compat_off.append(len(compat_pool))
        compat_len.append(len(scalars))
        compat_pool.extend(scalars)

    compose_key = [pack_compose_key(a, b) for a, b, _ in tables["compose"]]
    compose_out = [cp for _, _, cp in tables["compose"]]

    def u32_array(name, values):
        body = ", ".join(f"0x{v:x}u" for v in values)
        return f"constexpr u32 {name}[{len(values)}] = {{{body}}};\n"

    def u64_array(name, values):
        body = ", ".join(f"0x{v:x}ull" for v in values)
        return f"constexpr u64 {name}[{len(values)}] = {{{body}}};\n"

    parts = [
        "// Code generated by tools/gen_unicode_tables.py; do not edit.\n",
        "// Data: Unicode Character Database, Unicode 18.0.0\n",
        "// (Unicode License; see third_party/unicode/LICENSE).\n",
        '#include "unicode/unicode_tables.h"\n\n',
        '#include "fpag/base/numeric.h"\n\n',
        "namespace unicode::detail {\nnamespace {\n",
        u32_array("XID_START", flatten_ranges(tables["xid_start"])),
        u32_array("XID_CONTINUE", flatten_ranges(tables["xid_continue"])),
        u32_array("CCC_CP", [cp for cp, _ in tables["ccc"]]),
        u32_array("CCC_VALUE", [v for _, v in tables["ccc"]]),
        u32_array("CANON_CP", canon_cp),
        u32_array("CANON_A", canon_a),
        u32_array("CANON_B", canon_b),
        u32_array("COMPAT_CP", compat_cp),
        u32_array("COMPAT_OFF", compat_off),
        u32_array("COMPAT_LEN", compat_len),
        u32_array("COMPAT_POOL", compat_pool),
        u64_array("COMPOSE_KEY", compose_key),
        u32_array("COMPOSE_OUT", compose_out),
        "\n",
        _CPLUSPLUS_IMPL,
    ]
    return "".join(parts)


if __name__ == "__main__":
    sys.exit(main())
