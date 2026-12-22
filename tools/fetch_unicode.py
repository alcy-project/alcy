#!/usr/bin/env python3

# Copyright 2026 The Alcy Project Authors
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""Fetches the pinned Unicode Character Database into third_party/unicode.

Manually run, never by the build: the vendored files are committed, and
this script exists so an upgrade is a reviewed edit of VERSION plus two
hashes, not a hunt through the UCD layout.

    uv run ./tools/fetch_unicode.py
    uv run ./tools/fetch_unicode.py --check   # verify the vendored files

The version, URLs, and hashes below are the contract: change VERSION,
run the script, and commit what it writes.
"""

import argparse
import hashlib
import sys
import urllib.request
from pathlib import Path

VERSION = "18.0.0"
BASE = f"https://www.unicode.org/Public/{VERSION}/ucd"

# path under third_party/unicode/ <- (remote path under ucd/, sha256)
FILES = {
    "UnicodeData.txt": (
        "UnicodeData.txt",
        "0736451de439ae7baf1425136617da495e09ee5afbe6e394374db7009ea08950",
    ),
    "DerivedCoreProperties.txt": (
        "DerivedCoreProperties.txt",
        "09c928886a178fcafd93c29e4bd59073a058e5a100b716d425cb563ab50f68c9",
    ),
    "DerivedNormalizationProps.txt": (
        "DerivedNormalizationProps.txt",
        "98ac7f67d985fe781e317f6182e885e94cabb0c314769e6dd73e48b226931ccd",
    ),
    "GraphemeBreakProperty.txt": (
        "auxiliary/GraphemeBreakProperty.txt",
        "0839dcb79e4ac639ecd538b1abf7c9d22e3f9dd265b7e182d33627aa4d75b45a",
    ),
    "GraphemeBreakTest.txt": (
        "auxiliary/GraphemeBreakTest.txt",
        "b0cf047ee94485bbdc846de2b902f5f8a815f6b674f9d04223cddadd91c9df31",
    ),
    "emoji-data.txt": (
        "emoji/emoji-data.txt",
        "80d00f8e616a0ef27fd6b8de3b758c06383b5d917e2977709578e68baf733bf1",
    ),
    "NormalizationTest.txt": (
        "NormalizationTest.txt",
        "25a50d816764b04abfb4a646d3eb2b2a803284c3873d9a06757b94fe4513dde3",
    ),
}

LICENSE_URL = "https://www.unicode.org/license.txt"
LICENSE_SHA256 = "e7a93b009565cfce55919a381437ac4db883e9da2126fa28b91d12732bc53d96"


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--check",
        action="store_true",
        help="verify the vendored files against the pins",
    )
    args = parser.parse_args()

    dest_dir = Path(__file__).resolve().parent.parent / "third_party" / "unicode"
    if not args.check:
        dest_dir.mkdir(parents=True, exist_ok=True)

    ok = True
    entries = dict(FILES)
    entries["LICENSE"] = (None, LICENSE_SHA256)
    for name, (remote, expected) in sorted(entries.items()):
        target = dest_dir / name
        if args.check:
            if not target.is_file():
                print(f"missing: {target}")
                ok = False
                continue
            actual = sha256_bytes(target.read_bytes())
            status = "ok" if actual == expected else "MISMATCH"
            if actual != expected:
                ok = False
            print(f"{status} {name}")
            continue
        url = LICENSE_URL if remote is None else f"{BASE}/{remote}"
        print(f"fetching {url}")
        with urllib.request.urlopen(url) as response:
            data = response.read()
        actual = sha256_bytes(data)
        if actual != expected:
            print(f"hash mismatch for {name}: got {actual}, want {expected}")
            return 1
        target.write_bytes(data)
        print(f"wrote {target} ({len(data)} bytes)")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
