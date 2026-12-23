// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "unicode/unicode.h"

#include <string>
#include <string_view>

#include "doctest/doctest.h"
#include "fpag/base/numeric.h"

namespace unicode {
namespace {

TEST_CASE("UTF-8 validation accepts well-formed input") {
  CHECK(is_well_formed(""));
  CHECK(is_well_formed("plain ascii"));
  CHECK(is_well_formed("\xC3\xA9"));          // e acute, 2 bytes
  CHECK(is_well_formed("\xE2\x82\xAC"));      // euro sign, 3 bytes
  CHECK(is_well_formed("\xF0\x9F\x98\x80"));  // U+1F600, 4 bytes
  CHECK(
      is_well_formed(std::string("a\xC3\xA9"
                                 "b\xE2\x82\xAC",
                                 7)));
  CHECK(is_well_formed(std::string("\xEF\xBB\xBF", 3)));
}

TEST_CASE("UTF-8 validation names the first offender") {
  SUBCASE("stray continuation byte") {
    const Utf8Report report = validate_utf8(
        "a\x80"
        "b");
    CHECK(report.total == 1);
    CHECK(report.reported() == 1);
    CHECK(report.spots[0].offset == 1);
    CHECK(report.spots[0].length == 1);
  }
  SUBCASE("overlong two-byte form") {
    // C0 AF decodes to '/': not a scalar.
    const Utf8Report report = validate_utf8("\xC0\xAF");
    CHECK(report.total == 1);
    CHECK(report.spots[0].offset == 0);
    CHECK(report.spots[0].length == 2);
  }
  SUBCASE("overlong three-byte form") {
    const Utf8Report report = validate_utf8("\xE0\x80\xAF");
    CHECK(report.total == 1);
    CHECK(report.spots[0].offset == 0);
    CHECK(report.spots[0].length == 3);
  }
  SUBCASE("surrogate") {
    const Utf8Report report = validate_utf8("\xED\xA0\x80");
    CHECK(report.total == 1);
    CHECK(report.spots[0].offset == 0);
    CHECK(report.spots[0].length == 3);
  }
  SUBCASE("one past the last scalar") {
    const Utf8Report report = validate_utf8("\xF4\x90\x80\x80");
    CHECK(report.total == 1);
    CHECK(report.spots[0].offset == 0);
    CHECK(report.spots[0].length == 4);
  }
  SUBCASE("a lead byte the alphabet does not grant is each byte an error") {
    const Utf8Report report = validate_utf8("\xF8\x88\x80\x80\x80");
    CHECK(report.total == 5);
    CHECK(report.reported() == 5);
    CHECK(report.spots[0].offset == 0);
    CHECK(report.spots[0].length == 1);
  }
  SUBCASE("sequence truncated at the end") {
    const Utf8Report report = validate_utf8("\xE4\xB8");
    CHECK(report.total == 1);
    CHECK(report.spots[0].length == 2);
  }
  SUBCASE("several invalid sequences are all counted") {
    const Utf8Report report =
        validate_utf8(std::string("a\x80"
                                  "b\x80"
                                  "c\x80",
                                  6));
    CHECK(report.total == 3);
    CHECK(report.reported() == 3);
  }
  SUBCASE("the spot list caps at eight entries") {
    const std::string input(24, '\x80');
    const Utf8Report report = validate_utf8(input);
    CHECK(report.total == 24);
    CHECK(report.reported() == 8);
  }
}

TEST_CASE("decode_scalar reads a scalar or refuses") {
  Scalar scalar;
  CHECK(decode_scalar("a", 0, &scalar));
  CHECK(scalar.value == 0x61);
  CHECK(scalar.length == 1);
  CHECK(decode_scalar("\xC3\xA9", 0, &scalar));
  CHECK(scalar.value == 0xE9);
  CHECK(scalar.length == 2);
  CHECK(decode_scalar("\xE2\x82\xAC", 0, &scalar));
  CHECK(scalar.value == 0x20AC);
  CHECK(scalar.length == 3);
  CHECK(decode_scalar("\xF0\x9F\x98\x80", 0, &scalar));
  CHECK(scalar.value == 0x1F600);
  CHECK(scalar.length == 4);
  CHECK_FALSE(decode_scalar("\x80", 0, &scalar));
  CHECK_FALSE(decode_scalar("\xC3", 0, &scalar));
  CHECK_FALSE(decode_scalar("\xE2\x82", 0, &scalar));
  CHECK_FALSE(decode_scalar("\xED\xA0\x80", 0, &scalar));
}

TEST_CASE("XID properties classify scalars for identifiers") {
  CHECK(is_xid_start(0x41));        // A
  CHECK(is_xid_start(0x61));        // a
  CHECK_FALSE(is_xid_start(0x5F));  // U+005F is not a start
  CHECK(is_xid_continue(0x5F));     // ...but is a continue
  CHECK_FALSE(is_xid_start(0x30));  // 0
  CHECK(is_xid_continue(0x30));
  CHECK(is_xid_start(0x00C0));        // A with grave
  CHECK(is_xid_start(0x4E00));        // CJK unified ideograph
  CHECK(is_xid_start(0x3042));        // hiragana A
  CHECK(is_xid_start(0xFF21));        // fullwidth A
  CHECK(is_xid_start(0x1E01));        // a with ring below
  CHECK_FALSE(is_xid_start(0x0660));  // Arabic-Indic digit
  CHECK(is_xid_continue(0x0660));
  CHECK_FALSE(is_xid_start(0x0300));     // combining grave
  CHECK(is_xid_continue(0x0300));        // combining marks continue
  CHECK_FALSE(is_xid_continue(0x200C));  // ZWNJ excluded
  CHECK_FALSE(is_xid_continue(0x200D));  // ZWJ excluded
  CHECK_FALSE(is_xid_start(0x200D));
  CHECK_FALSE(is_xid_start(0x10FFFF));
  CHECK_FALSE(is_xid_continue(0x10FFFF));
}

TEST_CASE("NFC composes canonically equivalent sequences") {
  // e + U+0301 -> U+00E9
  CHECK(nfc("e\xCC\x81") == "\xC3\xA9");
  CHECK(nfc("\xC3\xA9") == "\xC3\xA9");
  // D + U+0307 -> U+1E0A
  CHECK(nfc("D\xCC\x87") == "\xE1\xB8\x8A");
  CHECK(nfc("\xE1\xB8\x8A") == "\xE1\xB8\x8A");
  // U+2126 OHM SIGN decomposes to U+03A9 OMEGA
  CHECK(nfc("\xE2\x84\xA6") == "\xCE\xA9");
  // U+0958 decomposes canonically and must not recompose (excluded pair)
  CHECK(nfc("\xE0\xA5\x98") == "\xE0\xA4\x95\xE0\xA4\xBC");
  // Ordering: a + U+0325 (ccc 220) + U+0301 (ccc 230) composes to U+1E01 U+0301
  CHECK(nfc("a\xCC\xA5\xCC\x81") == "\xE1\xB8\x81\xCC\x81");
  // ... whichever order the input writes the marks in
  CHECK(nfc("a\xCC\x81\xCC\xA5") == "\xE1\xB8\x81\xCC\x81");
  // e + U+0301 (230) + U+0327 (202) reorders, then composes the cedilla
  CHECK(nfc("e\xCC\x81\xCC\xA7") == "\xC8\xA9\xCC\x81");
}

TEST_CASE("Hangul syllables compose algorithmically") {
  // L V -> LV
  CHECK(nfc("\xE1\x84\x80\xE1\x85\xA1") == "\xEA\xB0\x80");
  // L V T -> LVT
  CHECK(nfc("\xE1\x84\x80\xE1\x85\xA1\xE1\x86\xA8") == "\xEA\xB0\x81");
  // The mark between V and T blocks the T from composing
  CHECK(nfc("\xE1\x84\x80\xE1\x85\xA1\xCC\x81\xE1\x86\xA8") ==
        "\xEA\xB0\x80\xCC\x81\xE1\x86\xA8");
  // A precomposed syllable is its own NFC form
  CHECK(nfc("\xEA\xB0\x80") == "\xEA\xB0\x80");
}

TEST_CASE("NFC leaves compatibility characters alone") {
  // Roman numeral one: compatibility decomposition only
  CHECK(nfc("\xE2\x85\xA0") == "\xE2\x85\xA0");
  // ffi ligature: compatibility decomposition only
  CHECK(nfc("\xEF\xAC\x83") == "\xEF\xAC\x83");
}

}  // namespace
}  // namespace unicode
