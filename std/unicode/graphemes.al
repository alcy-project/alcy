// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// `alcy/std/unicode`: grapheme cluster segmentation (UAX #29 extended).

// The cursor walks a `str` one extended grapheme cluster at a time.
// No allocation; the state is a handful of scalars.

// GCB class codes from GraphemeBreakProperty.txt:
const OTHER: u32 := 0u32
const CONTROL: u32 := 1u32
const CR_C: u32 := 2u32
const LF_C: u32 := 3u32
const EXTEND: u32 := 4u32
const ZWJ_C: u32 := 5u32
const RI_C: u32 := 6u32
const PREPEND: u32 := 7u32
const SPACINGMARK: u32 := 8u32
const L_C: u32 := 9u32
const V_C: u32 := 10u32
const T_C: u32 := 11u32
const LV_C: u32 := 12u32
const LVT_C: u32 := 13u32

use package::tables::GCB_START
use package::tables::GCB_START_LEN
use package::tables::GCB_END
use package::tables::GCB_CLASS
use package::tables::INCB_START
use package::tables::INCB_START_LEN
use package::tables::INCB_END
use package::tables::INCB_CLASS
use package::tables::EXTPICT_START
use package::tables::EXTPICT_START_LEN
use package::tables::EXTPICT_END

fn is_controlish(c: u32) -> bool {
  ret c == CONTROL || c == CR_C || c == LF_C
}

fn is_hangul_no_break(l: u32, r: u32) -> bool {
  // GB6: L x (L|V|LV|LVT)
  if l == L_C && (r == L_C || r == V_C || r == LV_C || r == LVT_C) {
    ret true
  }
  // GB7: (LV|V) x (V|T)
  if (l == LV_C || l == V_C) && (r == V_C || r == T_C) {
    ret true
  }
  // GB8: (LVT|T) x T
  if (l == LVT_C || l == T_C) && r == T_C {
    ret true
  }
  ret false
}

// Lookup helpers over the generated tables. The GCB table is a
// sorted range list; INCB and EXTPICT likewise.
fn gcb_of(r: rune) -> u32 {
  mut lo := 0usize
  mut hi := GCB_START_LEN
  while lo < hi {
    mid := (lo + hi) / 2usize
    if (r as u32) < GCB_START[mid] {
      hi = mid
    } else if (r as u32) > GCB_END[mid] {
      lo = mid + 1usize
    } else {
      ret GCB_CLASS[mid]
    }
  }
  ret OTHER
}

fn incb_of(r: rune) -> u32 {
  mut lo := 0usize
  mut hi := INCB_START_LEN
  while lo < hi {
    mid := (lo + hi) / 2usize
    if (r as u32) < INCB_START[mid] {
      hi = mid
    } else if (r as u32) > INCB_END[mid] {
      lo = mid + 1usize
    } else {
      ret INCB_CLASS[mid]
    }
  }
  ret 0u32
}

fn is_ext_pict(r: rune) -> bool {
  mut lo := 0usize
  mut hi := EXTPICT_START_LEN
  while lo < hi {
    mid := (lo + hi) / 2usize
    if (r as u32) < EXTPICT_START[mid] {
      hi = mid
    } else if (r as u32) > EXTPICT_END[mid] {
      lo = mid + 1usize
    } else {
      ret true
    }
  }
  ret false
}

// The boundary state carried between scalars.
//
// prev_class is the Grapheme_Cluster_Break of the previous scalar
// (OTHER at the start). ri_run counts consecutive regional indicators
// ending at the previous scalar. before_pict records whether the
// previous scalar was ZWJ and the scalar before that an extended
// pictograph, i.e. the left side of GB11. conjunct_pending records
// whether the left context matches the GB9c pattern `Linker Extend*`.
struct SegmentState {
  prev_class: u32,
  ri_run: usize,
  before_pict: bool,
  conjunct_pending: bool,
}

fn new_state() -> SegmentState {
  ret SegmentState {
    prev_class: 0u32,
    ri_run: 0usize,
    before_pict: false,
    conjunct_pending: false,
  }
}

// Updates the GB9c left context (`Linker Extend*`) with one scalar.
// UAX #29 rev. 49 (Unicode 18) defines GB9c as
//   \p{InCB=Linker} \p{InCB=Extend}* × \p{InCB=Consonant}
fn gb9c_step(mut state: SegmentState, r: rune) -> SegmentState {
  incb := incb_of(r)
  mut pending := state.conjunct_pending
  if incb == 1u32 {
    // Linker: the context matches with zero trailing Extends.
    pending = true
  } else if incb == 3u32 {
    // Extend: keep a pending linker context, otherwise stay clear.
  } else {
    // Consonant or anything else ends the linker context.
    pending = false
  }
  ret SegmentState {
    prev_class: state.prev_class,
    ri_run: state.ri_run,
    before_pict: state.before_pict,
    conjunct_pending: pending,
  }
}

// Whether the pair (left, right) has a boundary between them, applying
// the extended-cluster rules in order. `right` is already known not to
// be the first scalar; `state` describes everything before the pair.
fn has_break(state: SegmentState, right: rune) -> bool {
  lc := state.prev_class
  rc := gcb_of(right)
  // GB4/GB5: break around controls (after GB3 below).
  if lc == CR_C && rc == LF_C {
    ret false
  }
  if is_controlish(lc) || is_controlish(rc) {
    ret true
  }
  if is_hangul_no_break(lc, rc) {
    ret false
  }
  // GB9: do not break before Extend or ZWJ.
  if rc == EXTEND || rc == ZWJ_C {
    ret false
  }
  // GB9a: do not break before SpacingMark.
  if rc == SPACINGMARK {
    ret false
  }
  // GB9b: do not break after Prepend.
  if lc == PREPEND {
    ret false
  }
  // GB9c: do not break before a consonant whose left context is
  // `Linker Extend*`.
  if incb_of(right) == 2u32 && state.conjunct_pending {
    ret false
  }
  // GB11: extended pictographic Extend* ZWJ x extended pictographic.
  if state.before_pict && is_ext_pict(right) {
    ret false
  }
  // GB12/GB13: RI pairs.
  if lc == RI_C && rc == RI_C {
    if state.ri_run % 2usize == 1usize {
      ret false
    }
    ret true
  }
  ret true
}

// A consuming cursor over a string's extended grapheme clusters.

// A consuming cursor over a string's extended grapheme clusters.
pub struct Graphemes {
  rest: str,
  state: SegmentState,
  pict_chain: bool,
}

impl Graphemes {
  pub fn into_iter(self: Graphemes) -> Graphemes {
    ret self
  }
}

impl Iterator < str > for Graphemes {
  fn next(mut self: &mut Self) -> Option<str> {
    total := str_len(self.rest)
    if total == 0usize {
      ret Option::None
    }
    mut consumed := 0usize
    mut st := self.state
    mut remaining := self.rest
    // Decode the first scalar; it always starts a cluster.
    match rune_from_str(remaining) {
      Option::None => {
        ret Option::None
      }
      Option::Some(pair) => {
        r := pair.0
        w := pair.1
        consumed = consumed + w
        remaining = str_slice(self.rest, consumed, total)
        st = gb9c_step(st, r)
        c := gcb_of(r)
        if c == RI_C {
          st.ri_run = 1usize
        } else {
          st.ri_run = 0usize
        }
        st.before_pict = false
        if is_ext_pict(r) {
          self.pict_chain = true
        }
        st.prev_class = c
      }
    }
    loop {
      if str_len(remaining) == 0usize {
        break
      }
      match rune_from_str(remaining) {
        Option::None => {
          break
        }
        Option::Some(pair) => {
          r := pair.0
          w := pair.1
          if has_break(st, r) {
            break
          }
          consumed = consumed + w
          remaining = str_slice(self.rest, consumed, total)
          st = gb9c_step(st, r)
          c := gcb_of(r)
          if c == RI_C {
            st.ri_run = st.ri_run + 1usize
          } else {
            st.ri_run = 0usize
          }
          // GB11 look-behind: after a ZWJ whose own look-behind holds.
          if c == ZWJ_C {
            st.before_pict = self.pict_chain
          } else if c == EXTEND {
            // extends keep the chain alive
          } else {
            st.before_pict = false
            self.pict_chain = is_ext_pict(r)
          }
          if is_ext_pict(r) {
            self.pict_chain = true
          }
          st.prev_class = c
        }
      }
    }
    result := str_slice(self.rest, 0usize, consumed)
    self.rest = str_slice(self.rest, consumed, total)
    self.state = st
    ret Option::Some(result)
  }
}

// A cursor over the extended grapheme clusters of `s`.
pub fn graphemes(s: str) -> Graphemes {
  ret Graphemes {
    rest: s,
    state: new_state(),
    pict_chain: false,
  }
}

// How many extended grapheme clusters `s` contains.
pub fn grapheme_count(s: str) -> usize {
  mut count := 0usize
  mut iter := graphemes(s)
  loop {
    match iter.next() {
      Option::Some(_) => {
        count = count + 1usize
      }
      Option::None => {
        break
      }
    }
  }
  ret count
}

#[when(testing)] {
  fn assert(ok: bool, what: str) {
    if !ok {
      panic(what)
    }
  }

  #[test]
  fn empty_text_has_no_clusters() {
    assert(grapheme_count("") == 0usize, "empty")
  }

  #[test]
  fn ascii_counts_one_per_scalar() {
    assert(grapheme_count("abc") == 3usize, "three letters")
    assert(grapheme_count("hello") == 5usize, "five letters")
  }

  #[test]
  fn combining_marks_join_their_base() {
    assert(grapheme_count("e\u{0301}") == 1usize, "e with acute is one")
    assert(grapheme_count("e\u{0301e}\u{0301}") == 2usize, "two accented letters")
  }

  #[test]
  fn crlf_stays_together() {
    assert(grapheme_count("\r\n") == 1usize, "crlf is one cluster")
    assert(grapheme_count("a\r\nb") == 3usize, "letters around crlf")
  }

  #[test]
  fn hangul_jamo_composes() {
    assert(grapheme_count("\u{1100}\u{1161}\u{11A8}") == 1usize, "jamo syllable")
    assert(grapheme_count("\u{AC00}") == 1usize, "precomposed syllable")
  }

  #[test]
  fn regional_indicators_pair_up() {
    assert(grapheme_count("\u{1F1E6}\u{1F1E7}") == 1usize, "one flag")
    assert(grapheme_count("\u{1F1E6}\u{1F1E7}\u{1F1E8}") == 2usize, "flag plus spare")
  }

  #[test]
  fn emoji_zwj_sequence_is_one_cluster() {
    assert(grapheme_count("\u{1F468}\u{200D}\u{1F4BB}") == 1usize, "technologist")
  }

  #[test]
  fn prepend_glues_to_what_follows() {
    assert(grapheme_count("\u{0601a}") == 1usize, "prepend joins")
  }
}
