// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

use std::core::str::str_byte
use std::core::str::str_len
use std::fmt::display::comp_pieces
use std::fmt::display::Display
use std::fmt::display::DisplayPrecision
use std::fmt::display::FloatFormat

// `alcy/std/fmt`: formatting into a caller's buffer.

// What a `write` produced: the bytes it placed in the buffer and
// the bytes the rendering needed in full. `written` never exceeds
// either, and `is_truncated` says the buffer was too small.
pub struct WriteOutcome {
  written: usize,
  required: usize,
}

impl WriteOutcome {
  // The bytes placed in the buffer.
  pub fn written(self: &Self) -> usize {
    ret self.written
  }

  // The bytes the rendering needed in full.
  pub fn required(self: &Self) -> usize {
    ret self.required
  }

  // Whether the buffer was too small for the whole rendering.
  pub fn is_truncated(self: &Self) -> bool {
    ret self.written < self.required
  }
}

pub fn write(comp fmt: str, buf: &mut [u8], args: ..) -> WriteOutcome {
  mut off := 0usize
  mut total := 0usize
  comp for p in comp_pieces(fmt) {
    comp if p.is_arg {
      mut n := 0usize
      comp if p.precision == 255 {
        n = args[p.arg].display(buf[off..])
      } else {
        mut float_fmt := FloatFormat::trimmed()
        if p.precision != 255 {
          float_fmt = FloatFormat::fixed(p.precision as u8)
        }
        n = args[p.arg].display_precision(float_fmt, buf[off..])
      }
      total += n
      if off < buf.len() {
        mut room := buf.len() - off
        if n < room {
          room = n
        }
        off += room
      }
    } else {
      lit := p.literal
      n := str_len(lit)
      total += n
      mut i := 0usize
      while i < n && off < buf.len() {
        buf[off] = str_byte(lit, i)
        off += 1
        i += 1
      }
    }
  }
  ret WriteOutcome { written: off, required: total }
}
