// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// `alcy/std/unicode`: UAX #31 identifier properties.
//
// XID_Start/XID_Continue of Unicode 18.0.0, minus U+200C and U+200D
// (zero-width joiners are not identifier characters). `XID_Continue`
// includes the underscore and ASCII digits, so the pair is everything a
// lexer needs: a start scalar may open an identifier, a continue scalar
// may appear after the first.

use package::tables::XID_START
use package::tables::XID_START_LEN
use package::tables::XID_CONTINUE
use package::tables::XID_CONTINUE_LEN

// Whether `r` may start an identifier.
pub fn is_xid_start(r: rune) -> bool {
  ret in_ranges(&XID_START, XID_START_LEN, r)
}

// Whether `r` may continue an identifier.
pub fn is_xid_continue(r: rune) -> bool {
  ret in_ranges(&XID_CONTINUE, XID_CONTINUE_LEN, r)
}

// The tables hold [start, end] ranges sorted by start; a scalar is in
// the set iff it lies inside one of them. The pair count is the array
// length over two.
fn in_ranges(ranges: &[u32], count: usize, r: rune) -> bool {
  mut lo := 0usize
  mut hi := count / 2usize
  while lo < hi {
    mid := (lo + hi) / 2usize
    start := ranges[mid * 2usize]
    if (r as u32) < start {
      hi = mid
    } else if (r as u32) > ranges[mid * 2usize + 1usize] {
      lo = mid + 1usize
    } else {
      ret true
    }
  }
  ret false
}

#[when(testing)] {
  fn assert(ok: bool, what: str) {
    if !ok {
      panic(what)
    }
  }

  fn r32(x: u32) -> rune {
    ret rune_from_u32(x).or_panic("scalar")
  }

  #[test]
  fn ascii_letters_start_identifiers() {
    assert(is_xid_start(r32(0x41u32)), "A starts")
    assert(is_xid_start(r32(0x61u32)), "a starts")
    assert(is_xid_start(r32(0x00C0u32)), "A-grave starts")
    assert(is_xid_start(r32(0x4E00u32)), "CJK starts")
    assert(is_xid_start(r32(0x3042u32)), "hiragana starts")
  }

  #[test]
  fn underscore_and_digits_continue() {
    assert(is_xid_continue(r32(0x5Fu32)), "underscore continues")
    assert(!is_xid_start(r32(0x5Fu32)), "underscore does not start")
    assert(!is_xid_start(r32(0x30u32)), "digit does not start")
    assert(is_xid_continue(r32(0x30u32)), "digit continues")
    assert(is_xid_continue(r32(0x0300u32)), "combining mark continues")
  }

  #[test]
  fn zero_width_joiners_are_not_identifier_characters() {
    assert(!is_xid_continue(r32(0x200Cu32)), "ZWNJ excluded")
    assert(!is_xid_continue(r32(0x200Du32)), "ZWJ excluded")
    assert(!is_xid_start(r32(0x200Du32)), "ZWJ does not start")
  }
}
