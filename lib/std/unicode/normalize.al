// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// `alcy/std/unicode`: normalization-form verdicts (UAX #15).
//
// These predicates are allocation-free: they answer whether a `str`
// is already in a given form without building the normalized text.
// Building normalized text needs an owned buffer; the conversions
// that return one live in `text` (`String::nfc` and friends), which
// is where allocation is allowed. Detection here, production there.

use package::tables::CCC_CP
use package::tables::CCC_CP_LEN
use package::tables::CCC_VALUE
use package::tables::CANON_CP
use package::tables::CANON_CP_LEN
use package::tables::CANON_A
use package::tables::CANON_B
use package::tables::COMPAT_CP
use package::tables::COMPAT_CP_LEN
use package::tables::COMPAT_OFF
use package::tables::COMPAT_LEN
use package::tables::COMPAT_POOL
use package::tables::COMPOSE_KEY
use package::tables::COMPOSE_KEY_LEN
use package::tables::COMPOSE_OUT

// Whether `s` is in Normalization Form C.
pub fn is_nfc(s: str) -> bool {
  ret is_form(s, false, false)
}

// Whether `s` is in Normalization Form D.
pub fn is_nfd(s: str) -> bool {
  ret is_form(s, true, false)
}

// Whether `s` is in Normalization Form KC.
pub fn is_nfkc(s: str) -> bool {
  ret is_form(s, false, true)
}

// Whether `s` is in Normalization Form KD.
pub fn is_nfkd(s: str) -> bool {
  ret is_form(s, true, true)
}

fn combining_class(r: rune) -> u32 {
  mut lo := 0usize
  mut hi := CCC_CP_LEN
  while lo < hi {
    mid := (lo + hi) / 2usize
    if (r as u32) < CCC_CP[mid] {
      hi = mid
    } else if (r as u32) > CCC_CP[mid] {
      lo = mid + 1usize
    } else {
      ret CCC_VALUE[mid]
    }
  }
  ret 0u32
}

fn canon_index(r: rune) -> Option<usize> {
  mut lo := 0usize
  mut hi := CANON_CP_LEN
  while lo < hi {
    mid := (lo + hi) / 2usize
    if (r as u32) < CANON_CP[mid] {
      hi = mid
    } else if (r as u32) > CANON_CP[mid] {
      lo = mid + 1usize
    } else {
      ret Option::Some(mid)
    }
  }
  ret Option::None
}

fn compat_index(r: rune) -> Option<usize> {
  mut lo := 0usize
  mut hi := COMPAT_CP_LEN
  while lo < hi {
    mid := (lo + hi) / 2usize
    if (r as u32) < COMPAT_CP[mid] {
      hi = mid
    } else if (r as u32) > COMPAT_CP[mid] {
      lo = mid + 1usize
    } else {
      ret Option::Some(mid)
    }
  }
  ret Option::None
}

fn has_decomp(r: rune, compat: bool) -> bool {
  match canon_index(r) {
    Option::Some(_) => {
      ret true
    }
    Option::None => {}
  }
  if compat {
    match compat_index(r) {
      Option::Some(_) => {
        ret true
      }
      Option::None => {}
    }
  }
  ret false
}

fn is_form(s: str, decomposed: bool, compat: bool) -> bool {
  mut rest := s
  mut last_ccc := 0u32
  mut starter := zero_rune()
  mut have_starter := false
  loop {
    match rune_from_str(rest) {
      Option::None => {
        break
      }
      Option::Some(pair) => {
        r := pair.0
        width := pair.1
        rest = str_slice(rest, width, str_len(rest))
        ccc := combining_class(r)
        if ccc == 0u32 {
          if has_decomp(r, compat) && (decomposed || !composed_result(r)) {
            // A starter that still carries a decomposition the form
            // should have applied (or undone). Composed forms keep
            // scalars that are composition results; every scalar with
            // a decomposition that is not a composition result is out.
            ret false
          }
          // Second elements with class 0 (spacing marks, Hangul
          // jamo) compose only across a clean mark run; seeing an
          // uncomposed pair means this is not a composed form.
          if !decomposed && have_starter && last_ccc == 0u32 && composable_any(starter, r) {
            ret false
          }
          last_ccc = 0u32
          starter = r
          have_starter = true
          continue
        }
        if ccc < last_ccc {
          ret false
        }
        prev_ccc := last_ccc
        last_ccc = ccc
        if has_decomp(r, compat) {
          ret false
        }
        // prev_ccc < ccc means no equal-or-higher class mark sits
        // between the starter and this mark, so the pair may compose.
        if !decomposed && have_starter && ccc > prev_ccc && composable(starter, r) {
          ret false
        }
      }
    }
  }
  ret true
}

fn zero_rune() -> rune {
  match rune_from_u32(0u32) {
    Option::Some(r) => {
      ret r
    }
    Option::None => {
      ret rune_from_u32(0x61u32).or_panic("zero is a scalar")
    }
  }
}

fn composed_result(r: rune) -> bool {
  idx := canon_index(r)
  match idx {
    Option::None => {
      ret false
    }
    Option::Some(i) => {
      first := CANON_A[i]
      second := CANON_B[i]
      if second == 0xFFFFFFFFu32 {
        ret false
      }
      match rune_from_u32(first) {
        Option::None => {
          ret false
        }
        Option::Some(f) => {
          match rune_from_u32(second) {
            Option::None => {
              ret false
            }
            Option::Some(sec) => {
              // Excluded pairs never compose; the COMPOSE table is the
              // authority. Membership in it is exactly "is a result".
              ret composable_result_of(f, sec, r)
            }
          }
        }
      }
    }
  }
}

fn composable_result_of(a: rune, b: rune, want: rune) -> bool {
  key := ((a as u32) as u64) << 42u64 | ((b as u32) as u64) << 21u64
  mut lo := 0usize
  mut hi := COMPOSE_KEY_LEN
  while lo < hi {
    mid := (lo + hi) / 2usize
    entry := COMPOSE_KEY[mid]
    if entry == key {
      ret COMPOSE_OUT[mid] == (want as u32)
    } else if entry < key {
      lo = mid + 1usize
    } else {
      hi = mid
    }
  }
  ret false
}

fn composable_any(starter: rune, r: rune) -> bool {
  s := starter as u32
  c := r as u32
  // Hangul: choseong + jungseong, or an L-less syllable plus jongseong.
  if s >= 0x1100u32 && s < 0x1100u32 + 19u32 && c >= 0x1161u32 && c < 0x1161u32 + 21u32 {
    ret true
  }
  if s >= 0xAC00u32 && s < 0xAC00u32 + 11172u32 && (s - 0xAC00u32) % 28u32 == 0u32 && c > 0x11A7u32 && c < 0x11A7u32 + 28u32 {
    ret true
  }
  ret composable(starter, r)
}

fn composable(starter: rune, r: rune) -> bool {
  match rune_from_u32(starter as u32) {
    Option::None => {
      ret false
    }
    Option::Some(_) => {}
  }
  key := ((starter as u32) as u64) << 42u64 | ((r as u32) as u64) << 21u64
  mut lo := 0usize
  mut hi := COMPOSE_KEY_LEN
  while lo < hi {
    mid := (lo + hi) / 2usize
    entry := COMPOSE_KEY[mid]
    if entry == key {
      ret true
    } else if entry < key {
      lo = mid + 1usize
    } else {
      hi = mid
    }
  }
  sv := starter as u32
  rv := r as u32
  if sv >= 0x1100u32 && sv < 0x1100u32 + 19u32 && rv >= 0x1161u32 && rv < 0x1161u32 + 21u32 {
    ret true
  }
  if sv >= 0xAC00u32 && sv < 0xAC00u32 + 11172u32 {
    sidx := sv - 0xAC00u32
    if sidx % 28u32 == 0u32 && rv > 0x11A7u32 && rv < 0x11A7u32 + 28u32 {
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

  #[test]
  fn ascii_is_every_form() {
    assert(is_nfc("hello"), "ascii is nfc")
    assert(is_nfd("hello"), "ascii is nfd")
    assert(is_nfkc("hello"), "ascii is nfkc")
    assert(is_nfkd("hello"), "ascii is nfkd")
  }

  #[test]
  fn precomposed_e_acute_is_nfc_not_nfd() {
    assert(is_nfc("\u{00e9}"), "precomposed e-acute is nfc")
    assert(!is_nfd("\u{00e9}"), "precomposed e-acute is not nfd")
  }

  #[test]
  fn decomposed_e_acute_is_nfd_not_nfc() {
    assert(is_nfd("e\u{0301}"), "decomposed e-acute is nfd")
    assert(!is_nfc("e\u{0301}"), "decomposed e-acute is not nfc")
  }

  #[test]
  fn ohm_sign_is_neither_nfc_nor_nfd() {
    assert(!is_nfc("\u{2126}"), "ohm is not nfc")
    assert(!is_nfd("\u{2126}"), "ohm is not nfd")
  }

  #[test]
  fn ligature_is_nfc_but_not_nfkc() {
    assert(is_nfc("\u{FB03}"), "ffi ligature is nfc")
    assert(!is_nfkc("\u{FB03}"), "ffi ligature is not nfkc")
  }

  #[test]
  fn combining_order_matters() {
    assert(is_nfd("a\u{0325}\u{0301}"), "ordered marks are nfd")
    assert(!is_nfd("a\u{0301}\u{0325}"), "reversed marks are not nfd")
  }
}
