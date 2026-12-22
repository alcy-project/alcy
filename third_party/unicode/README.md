# Unicode Character Database (pinned)

This directory holds the pinned copy of the Unicode Character Database
(UCD) the compiler and the standard library are built against. The
version is pinned in `tools/fetch_unicode.py` (`VERSION`); nothing
downloads it at build time and nothing edits these files in place.

Current pin: **Unicode 18.0.0** (published 2026-09-16).

## Files

| File | Used for |
| --- | --- |
| `UnicodeData.txt` | Scalar values, canonical combining classes, canonical/compatibility decompositions |
| `DerivedCoreProperties.txt` | `XID_Start`, `XID_Continue`, `Indic_Conjunct_Break` |
| `DerivedNormalizationProps.txt` | `Full_Composition_Exclusion` (NFC/NFD composition exclusions) |
| `GraphemeBreakProperty.txt` | UAX #29 grapheme cluster break classes |
| `emoji-data.txt` | `Extended_Pictographic` (UAX #29 GB11) |
| `NormalizationTest.txt` | Conformance data, `tools/check_unicode.py` |
| `GraphemeBreakTest.txt` | Conformance data, `tools/check_unicode.py` |

## License

The UCD is distributed under the Unicode License; see `LICENSE`. The
files are copied verbatim from <https://www.unicode.org/Public/18.0.0/ucd/>.
The generated artifacts that embed these tables (compiler tables and
`lib/std/unicode/tables.al`) carry a copyright notice naming Unicode,
Inc.

## Updating

1. Edit `VERSION` and the per-file SHA-256 in `tools/fetch_unicode.py`.
2. Run `uv run ./tools/fetch_unicode.py`.
3. Regenerate the tables (`tools/gen_unicode_tables.py`) and run
   `tools/check_unicode.py`.
4. Review the spec's Unicode-version notes (`docs/spec/`) and bump them.
