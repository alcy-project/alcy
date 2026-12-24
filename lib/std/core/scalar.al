// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// `alcy/std/core`: the two text scalar types and their construction.
//
// A `char` holds an ASCII scalar and a `rune` holds a Unicode scalar.
// Both are compiler-known types, so the only way to build one from a
// wider integer is through an intrinsic whose precondition is checked
// here. The unchecked intrinsics are unsafe and stay inside this module.

use package::string::error_len_at

pub unsafe intrinsic fn char_from_u8_unchecked(value: u8) -> char

pub unsafe intrinsic fn rune_from_u32_unchecked(value: u32) -> rune

// The char a byte names, or None when the byte is not ASCII.
pub fn char_from_u8(value: u8) -> Option<char> {
  if value > 0x7Fu8 {
    ret Option::None
  }
  ret Option::Some(unsafe { char_from_u8_unchecked(value) })
}

// The char a scalar names, or None when the scalar is not ASCII.
pub fn char_from_rune(value: rune) -> Option<char> {
  code := value as u32
  if code > 0x7Fu32 {
    ret Option::None
  }
  ret Option::Some(unsafe { char_from_u8_unchecked(code as u8) })
}

// The rune an ASCII byte widens to. This is the named, discoverable
// spelling of `(value as rune)`; a `char` is already a scalar, so the
// cast cannot fail and needs no check.
pub fn rune_from_char(value: char) -> rune {
  ret (value as rune)
}

// The rune a 32-bit word names, or None for a surrogate or a value
// past the last scalar.
pub fn rune_from_u32(value: u32) -> Option<rune> {
  if value > 0x10FFFFu32 {
    ret Option::None
  }
  if value >= 0xD800u32 && value <= 0xDFFFu32 {
    ret Option::None
  }
  ret Option::Some(unsafe { rune_from_u32_unchecked(value) })
}

// The first scalar the bytes spell and the bytes it took, or the
// offset that did not decode. The caller keeps the rest of the view.
pub fn rune_from_utf8(bytes: &[u8]) -> Result<(rune, usize), Utf8Error> {
  if bytes.len() == 0 {
    ret Result::Err(Utf8Error { valid_up_to: 0, error_len: Option::None })
  }
  n := utf8_scalar_length(bytes, 0)
  if n == 0 {
    ret Result::Err(Utf8Error { valid_up_to: 0, error_len: error_len_at(bytes, 0) })
  }
  mut code := 0u32
  if n == 1 {
    code = bytes[0] as u32
  } else {
    first := bytes[0]
    if n == 2 {
      code = (first & 0x1Fu8) as u32
    } else if n == 3 {
      code = (first & 0x0Fu8) as u32
    } else {
      code = (first & 0x07u8) as u32
    }
    mut i := 1 as usize
    while i < n {
      code = (code << 6) | ((bytes[i] & 0x3Fu8) as u32)
      i = i + 1
    }
  }
  ret Result::Ok((unsafe { rune_from_u32_unchecked(code) }, n))
}

// The byte length of the scalar that starts at `at` in a str, or zero
// when the bytes there do not spell one. A `str` is valid UTF-8, so
// this is only ever asked of a position the caller trusts.
fn str_scalar_length(s: str, at: usize) -> usize {
  ret utf8_scalar_length(str_bytes(s), at)
}

// The first scalar of a str and the bytes it took, or `None` when
// the view is empty. A `str` is valid UTF-8 by invariant, so there is
// no failure to report.
pub fn rune_from_str(s: str) -> Option<(rune, usize)> {
  total := str_len(s)
  if total == 0 {
    ret Option::None
  }
  n := str_scalar_length(s, 0)
  if n == 0 {
    ret Option::None
  }
  mut code := 0u32
  if n == 1 {
    code = str_byte(s, 0) as u32
  } else {
    first := str_byte(s, 0)
    if n == 2 {
      code = (first & 0x1Fu8) as u32
    } else if n == 3 {
      code = (first & 0x0Fu8) as u32
    } else {
      code = (first & 0x07u8) as u32
    }
    mut i := 1 as usize
    while i < n {
      code = (code << 6) | ((str_byte(s, i) & 0x3Fu8) as u32)
      i = i + 1
    }
  }
  ret Option::Some((unsafe { rune_from_u32_unchecked(code) }, n))
}
