#!/usr/bin/env python3

# Copyright 2026 The Alcy Project Authors
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""Checks the standard library's Unicode code against the UCD projects.

Builds a small scratch program around the `unicode` and `text`
packages and runs the two conformance files vendored under
`third_party/unicode/` through it:

  - NormalizationTest.txt: every row's five columns must satisfy the
    invariants the file states (c2 == NFC(c1) == NFC(c2) == NFC(c3),
    c4 == NFC(c4) == NFC(c5), and the NFD/NFKC/NFKD analogues).
  - GraphemeBreakTest.txt: every line's break vector must match the
    segmentation the `unicode` package returns.

The runner reads one case per stdin line (`N CP...` or `G CP...`) and
writes one verdict line per case, so the whole project is one process.
"""

import argparse
import hashlib
import os
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from utils.paths import project_root_dir

UCD = project_root_dir / "third_party" / "unicode"
SCRATCH = project_root_dir / "out" / "unicode-conformance"

RUNNER_TOML = """[package]
name = "conform"
version = "0.1.0"
license = "Apache-2.0"

[modules]
include = ["*"]

[[bin]]
name = "conform"
path = "main.al"

[dependencies]
"alcy/std/core" = {}
"alcy/std/alloc" = {}
"alcy/std/sort" = {}
"alcy/std/unicode" = {}
"alcy/std/text" = {}
"alcy/std/sys" = {}
"alcy/std/arch" = {}
"alcy/std/fmt" = {}
"alcy/std/path" = {}
"alcy/std/io" = {}
"""

RUNNER_AL = r"""// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Conformance runner for tools/check_unicode.py.
//
// One case per stdin line:
//
//   N 0065 0301   ->  hex NFC|NFD|NFKC|NFKD, '|'-separated
//   G 1F600 ...   ->  break vector "1,0,0,..." per scalar
//
// Generated into a scratch package by the driver; never built in-tree.

use std::io::reader::BufReader
use std::io::print::println
use std::core::str::str_len
use std::core::str::str_slice
use std::core::str::str_byte
use std::text::string::String
use std::unicode::graphemes::graphemes

fn hex_digit(b: u8) -> u32 {
  if b >= 0x30u8 && b <= 0x39u8 {
    ret (b - 0x30u8) as u32
  }
  if b >= 0x61u8 && b <= 0x66u8 {
    ret (b - 0x61u8) as u32 + 10u32
  }
  ret (b - 0x41u8) as u32 + 10u32
}

fn parse_hex(tok: str) -> u32 {
  mut v := 0u32
  mut i := 0usize
  while i < str_len(tok) {
    v = v * 16u32 + hex_digit(str_byte(tok, i))
    i = i + 1usize
  }
  ret v
}

fn putc(out: &mut String, b: u8) {
  out.push_char(char_from_u8(b).or_panic("ascii"))
}

fn emit_hex(out: &mut String, cp: u32) {
  digits := "0123456789ABCDEF"
  mut started := false
  mut shift := 28i32
  while shift >= 0i32 {
    nib := (cp >> (shift as u32)) & 0xFu32
    if nib != 0u32 || started || shift == 0i32 {
      putc(out, str_byte(digits, nib as usize))
      started = true
    }
    shift = shift - 4i32
  }
}

fn hex_of(out: &mut String, s: str) {
  mut first := true
  mut rest := s
  loop {
    match rune_from_str(rest) {
      Option::None => {
        break
      }
      Option::Some(pair) => {
        r := pair.0
        w := pair.1
        rest = str_slice(rest, w, str_len(rest))
        if !first {
          putc(out, 0x20u8)
        }
        first = false
        emit_hex(out, r as u32)
      }
    }
  }
}

fn build_text(codes: &[u32]) -> String {
  mut bytes: Vec<u8> := Vec::<u8>::new()
  mut i := 0usize
  while i < codes.len() {
    cp := codes[i]
    if cp < 0x80u32 {
      bytes.push(cp as u8)
    } else if cp < 0x800u32 {
      bytes.push((0xC0u32 | (cp >> 6u32)) as u8)
      bytes.push((0x80u32 | (cp & 0x3Fu32)) as u8)
    } else if cp < 0x10000u32 {
      bytes.push((0xE0u32 | (cp >> 12u32)) as u8)
      bytes.push((0x80u32 | ((cp >> 6u32) & 0x3Fu32)) as u8)
      bytes.push((0x80u32 | (cp & 0x3Fu32)) as u8)
    } else {
      bytes.push((0xF0u32 | (cp >> 18u32)) as u8)
      bytes.push((0x80u32 | ((cp >> 12u32) & 0x3Fu32)) as u8)
      bytes.push((0x80u32 | ((cp >> 6u32) & 0x3Fu32)) as u8)
      bytes.push((0x80u32 | (cp & 0x3Fu32)) as u8)
    }
    i = i + 1usize
  }
  ret String::try_from_slice(bytes.as_slice()).or_panic("built text is utf8")
}

fn tokenize(line: str) -> Vec<u32> {
  mut codes: Vec<u32> := Vec::<u32>::new()
  n := str_len(line)
  mut start := 2usize
  while start < n {
    mut end := start
    while end < n && str_byte(line, end) != 0x20u8 {
      end = end + 1usize
    }
    codes.push(parse_hex(str_slice(line, start, end)))
    start = end + 1usize
  }
  ret codes
}

fn emit_norm(s: str) {
  mut out := String::new()
  hex_of(&mut out, String::from(s).nfc().as_str())
  putc(&mut out, 0x7Cu8)
  hex_of(&mut out, String::from(s).nfd().as_str())
  putc(&mut out, 0x7Cu8)
  hex_of(&mut out, String::from(s).nfkc().as_str())
  putc(&mut out, 0x7Cu8)
  hex_of(&mut out, String::from(s).nfkd().as_str())
  println("{}", out.as_str())
}

fn emit_breaks(s: str) {
  mut out := String::new()
  mut iter := graphemes(s)
  mut first := true
  loop {
    match iter.next() {
      Option::None => {
        break
      }
      Option::Some(cluster) => {
        mut crest := cluster
        mut is_first_in_cluster := true
        loop {
          match rune_from_str(crest) {
            Option::None => {
              break
            }
            Option::Some(pair) => {
              crest = str_slice(crest, pair.1, str_len(crest))
              if !first {
                putc(&mut out, 0x2Cu8)
              }
              first = false
              if is_first_in_cluster {
                putc(&mut out, 0x31u8)
              } else {
                putc(&mut out, 0x30u8)
              }
              is_first_in_cluster = false
            }
          }
        }
      }
    }
  }
  println("{}", out.as_str())
}

fn process_line(line: str) {
  if str_len(line) == 0usize {
    ret
  }
  mode := str_byte(line, 0usize)
  codes := tokenize(line)
  text := build_text(codes.as_slice())
  if mode == 0x4Eu8 {
    emit_norm(text.as_str())
  } else {
    emit_breaks(text.as_str())
  }
}

fn main() -> i32 {
  mut reader := BufReader::stdin()
  loop {
    match reader.read_line() {
      Result::Err(_) => {
        break
      }
      Result::Ok(maybe) => {
        match maybe {
          Option::None => {
            break
          }
          Option::Some(bytes) => {
            match String::try_from_slice(bytes.as_slice()) {
              Result::Ok(line) => {
                process_line(line.as_str())
              }
              Result::Err(_) => {
                break
              }
            }
          }
        }
      }
    }
  }
  ret 0
}
"""


def verify_vendored():
    """The conformance files must be the ones fetch_unicode.py pinned."""
    from fetch_unicode import FILES

    for name, (_remote, expected) in FILES.items():
        path = UCD / name
        if not path.is_file():
            sys.exit(f"missing {path}; run tools/fetch_unicode.py")
        actual = hashlib.sha256(path.read_bytes()).hexdigest()
        if actual != expected:
            sys.exit(
                f"{path} does not match the pin in tools/fetch_unicode.py; "
                "run tools/fetch_unicode.py to repair"
            )


def alcy_binary(build_subdir: str) -> Path:
    alcy = project_root_dir / "out" / build_subdir / "alcy"
    if not alcy.is_file():
        alcy = alcy.with_suffix(".exe")
    return alcy


def build_runner(alcy: Path) -> Path:
    SCRATCH.mkdir(parents=True, exist_ok=True)
    (SCRATCH / "alcy.toml").write_text(RUNNER_TOML, encoding="utf-8")
    (SCRATCH / "main.al").write_text(RUNNER_AL, encoding="utf-8")
    exe_name = "conform.exe" if os.name == "nt" else "conform"
    result = subprocess.run(
        [str(alcy), "build", "-o", exe_name],
        cwd=SCRATCH,
        capture_output=True,
        text=True,
    )
    if result.returncode != 0:
        sys.exit(
            f"building the conformance runner failed:\n{result.stdout}{result.stderr}"
        )
    return SCRATCH / exe_name


def parse_hex_list(field: str) -> list[int]:
    field = field.strip()
    if not field:
        return []
    return [int(tok, 16) for tok in field.split()]


def normalization_cases() -> list[tuple[int, list[list[int]]]]:
    cases = []
    path = UCD / "NormalizationTest.txt"
    for lineno, raw in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        line = raw.split("#", 1)[0].strip()
        if not line or ";" not in line:
            continue
        fields = [f.strip() for f in line.split(";") if f.strip()]
        if len(fields) != 5:
            continue
        cols = [parse_hex_list(f) for f in fields]
        if any(len(c) == 0 for c in cols):
            continue
        cases.append((lineno, cols))
    return cases


def grapheme_cases() -> list[tuple[int, list[int], list[int]]]:
    cases = []
    path = UCD / "GraphemeBreakTest.txt"
    for lineno, raw in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        tokens = line.split()
        cps: list[int] = []
        breaks: list[int] = []
        pending_break = 1
        ok = True
        for tok in tokens:
            if tok == "÷":
                pending_break = 1
            elif tok == "×":
                pending_break = 0
            else:
                try:
                    cps.append(int(tok, 16))
                except ValueError:
                    ok = False
                    break
                breaks.append(pending_break)
                pending_break = 0
        if ok and cps:
            cases.append((lineno, cps, breaks))
    return cases


def run_cases(exe: Path, lines: list[str], expected_count: int) -> list[str]:
    proc = subprocess.run(
        [str(exe)],
        input="\n".join(lines) + "\n",
        capture_output=True,
        text=True,
    )
    if proc.returncode != 0:
        sys.exit(f"conformance runner failed ({proc.returncode}):\n{proc.stderr}")
    out = proc.stdout.splitlines()
    # Drop any trailing empty lines the joins may add.
    while out and out[-1] == "":
        out.pop()
    if len(out) != expected_count:
        sys.exit(
            f"conformance runner answered {len(out)} lines for {expected_count} cases"
        )
    return out


def fmt_hex(cps: list[int]) -> str:
    return " ".join(f"{c:X}" for c in cps)


def check_normalization(exe: Path) -> int:
    cases = normalization_cases()
    lines: list[str] = []
    for _lineno, cols in cases:
        for col in cols:
            lines.append("N " + fmt_hex(col))
    outputs = run_cases(exe, lines, len(lines))
    failures = 0
    shown = 0
    for idx, (lineno, cols) in enumerate(cases):
        # outputs[idx*5 + j] is the 4-tuple (NFC,NFD,NFKC,NFKD) of cols[j]
        got = []
        for j in range(5):
            parts = outputs[idx * 5 + j].split("|")
            if len(parts) != 4:
                print(
                    f"NormalizationTest.txt:{lineno}: malformed verdict "
                    f"{outputs[idx * 5 + j]!r}"
                )
                failures += 1
                continue
            got.append([parse_hex_list(p) for p in parts])
        if len(got) != 5:
            continue
        c1, c2, c3, c4, c5 = cols
        NFC, NFD, NFKC, NFKD = 0, 1, 2, 3
        expected = {
            (0, NFC): c2,
            (1, NFC): c2,
            (2, NFC): c2,
            (3, NFC): c4,
            (4, NFC): c4,
            (0, NFD): c3,
            (1, NFD): c3,
            (2, NFD): c3,
            (3, NFD): c5,
            (4, NFD): c5,
            (0, NFKC): c4,
            (1, NFKC): c4,
            (2, NFKC): c4,
            (3, NFKC): c4,
            (4, NFKC): c4,
            (0, NFKD): c5,
            (1, NFKD): c5,
            (2, NFKD): c5,
            (3, NFKD): c5,
            (4, NFKD): c5,
        }
        for (src_idx, form), want in expected.items():
            if got[src_idx][form] != want:
                failures += 1
                if shown < 10:
                    names = ["NFC", "NFD", "NFKC", "NFKD"]
                    print(
                        f"NormalizationTest.txt:{lineno}: "
                        f"{names[form]}({fmt_hex(cols[src_idx])}) = "
                        f"{fmt_hex(got[src_idx][form])}, want {fmt_hex(want)}"
                    )
                    shown += 1
    total = len(cases)
    if failures:
        print(f"NormalizationTest: {failures} invariant(s) failed over {total} rows")
    else:
        print(f"NormalizationTest: ok ({total} rows x 20 invariants)")
    return failures


def check_grapheme(exe: Path) -> int:
    cases = grapheme_cases()
    lines = ["G " + fmt_hex(cps) for _lineno, cps, _breaks in cases]
    outputs = run_cases(exe, lines, len(lines)) if lines else []
    failures = 0
    shown = 0
    for (lineno, cps, want), out in zip(cases, outputs, strict=True):
        got = [int(tok) for tok in out.split(",")] if out else []
        if got != want:
            failures += 1
            if shown < 10:
                print(
                    f"GraphemeBreakTest.txt:{lineno}: breaks({fmt_hex(cps)}) = "
                    f"{got}, want {want}"
                )
                shown += 1
    if failures:
        print(f"GraphemeBreakTest: {failures} row(s) failed over {len(cases)}")
    else:
        print(f"GraphemeBreakTest: ok ({len(cases)} rows)")
    return failures


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--build-subdir",
        default="build",
        help="Subdirectory inside out/ holding the alcy binary",
    )
    args = parser.parse_args()

    verify_vendored()
    alcy = alcy_binary(args.build_subdir)
    if not alcy.is_file():
        print(f"alcy binary not found at {alcy}; build first", file=sys.stderr)
        return 1
    exe = build_runner(alcy)
    failures = check_normalization(exe)
    failures += check_grapheme(exe)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
