// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// `alcy/std/fmt`: formatting into an owned string.

use std::core::str::str_byte
use std::core::str::str_len
use std::fmt::display::comp_pieces
use std::fmt::display::Display
use std::fmt::display::DisplayPrecision
use std::fmt::display::FloatFormat
use std::text::string::String

// The spare bytes from `off` as a writable view. The expansion
// reserves one byte past the measured total, so `off` always names a
// spare slot; the bytes are written before `set_len` records them.
fn spare_view(out: &mut String, off: usize) -> &mut [u8] {
  spare := unsafe { out.spare_capacity_mut() }
  ret unsafe {
    slice_from_parts_mut(&mut *(slice_at_mut(spare, off) as *mut u8), spare.len() - off)
  }
}

// A format precision of `255` means "not specified": the value is
// rendered with its default precision instead.
const PRECISION_DEFAULT: usize := 255usize

// The expansion body measures every piece first, then reserves exactly
// that many bytes and writes into the spare capacity. A rendering must
// not depend on the destination length, so both passes agree.
pub fn format(comp fmt: str, args: ..) -> String {
  mut total := 0usize
  comp for p in comp_pieces(fmt) {
    comp if p.is_arg {
      comp if p.precision == PRECISION_DEFAULT {
        mut empty := [0u8; 0]
        total += args[p.arg].display(&mut empty[..])
      } else {
        mut empty := [0u8; 0]
        mut float_fmt := FloatFormat::trimmed()
        if p.precision != PRECISION_DEFAULT {
          float_fmt = FloatFormat::fixed(p.precision as u8)
        }
        total += args[p.arg].display_precision(float_fmt, &mut empty[..])
      }
    } else {
      total += str_len(p.literal)
    }
  }
  mut out := String::with_capacity(total + 1)
  mut off := 0usize
  comp for p in comp_pieces(fmt) {
    comp if p.is_arg {
      comp if p.precision == PRECISION_DEFAULT {
        off += args[p.arg].display(spare_view(&mut out, off))
      } else {
        mut float_fmt := FloatFormat::trimmed()
        if p.precision != PRECISION_DEFAULT {
          float_fmt = FloatFormat::fixed(p.precision as u8)
        }
        off += args[p.arg].display_precision(float_fmt, spare_view(&mut out, off))
      }
    } else {
      lit := p.literal
      n := str_len(lit)
      mut i := 0usize
      spare := spare_view(&mut out, off)
      while i < n {
        spare[i] = str_byte(lit, i)
        i += 1
      }
      off += n
    }
  }
  unsafe { out.set_len(off) }
  ret out
}
