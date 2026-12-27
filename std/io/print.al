// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// `alcy/std/io`: writing to the standard output.
//
// Each print wrapper is an expansion: it formats its arguments into an
// owned string and writes that string to the named descriptor.

use std::core::str::str_byte
use std::core::str::str_len
use std::core::str::str_slice
use std::fmt::display::comp_pieces
use std::fmt::display::Display
use std::fmt::display::DisplayPrecision
use std::fmt::display::FloatFormat
use std::sys::error::ErrorKind
use std::sys::fd::Fd
use std::sys::raw::write_str
use std::text::string::String

fn emit(fd: Fd, text: str) {
  mut off := 0 as usize
  total := str_len(text)
  while off < total {
    match write_str(fd, str_slice(text, off, total)) {
      Result::Ok(n) => {
        if n == 0 {
          panic("writing stdout or stderr failed")
        }
        off = off + n
      }
      Result::Err(e) => {
        match e.kind() {
          ErrorKind::Interrupted => {}
          _ => {
            panic("writing stdout or stderr failed")
          }
        }
      }
    }
  }
}

// The spare bytes from `off` as a writable view. The expansions
// reserve one byte past the measured total, so `off` always names a
// spare slot; the bytes are written before `set_len` records them.
fn spare_view(out: &mut String, off: usize) -> &mut [u8] {
  spare := unsafe { out.spare_capacity_mut() }
  ret unsafe {
    slice_from_parts_mut(&mut *(slice_at_mut(spare, off) as *mut u8), spare.len() - off)
  }
}

pub fn print(comp fmt: str, args: ..) {
  mut total := 0usize
  comp for p in comp_pieces(fmt) {
    comp if p.is_arg {
      comp if p.precision == 255 {
        mut empty := [0u8; 0]
        total += args[p.arg].display(&mut empty[..])
      } else {
        mut empty := [0u8; 0]
        mut float_fmt := FloatFormat::trimmed()
        if p.precision != 255 {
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
      comp if p.precision == 255 {
        off += args[p.arg].display(spare_view(&mut out, off))
      } else {
        mut float_fmt := FloatFormat::trimmed()
        if p.precision != 255 {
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
  emit(Fd::stdout(), out.as_str())
}

pub fn println(comp fmt: str, args: ..) {
  mut total := 0usize
  comp for p in comp_pieces(fmt) {
    comp if p.is_arg {
      comp if p.precision == 255 {
        mut empty := [0u8; 0]
        total += args[p.arg].display(&mut empty[..])
      } else {
        mut empty := [0u8; 0]
        mut float_fmt := FloatFormat::trimmed()
        if p.precision != 255 {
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
      comp if p.precision == 255 {
        off += args[p.arg].display(spare_view(&mut out, off))
      } else {
        mut float_fmt := FloatFormat::trimmed()
        if p.precision != 255 {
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
  out.push_str("\n")
  emit(Fd::stdout(), out.as_str())
}

pub fn eprint(comp fmt: str, args: ..) {
  mut total := 0usize
  comp for p in comp_pieces(fmt) {
    comp if p.is_arg {
      comp if p.precision == 255 {
        mut empty := [0u8; 0]
        total += args[p.arg].display(&mut empty[..])
      } else {
        mut empty := [0u8; 0]
        mut float_fmt := FloatFormat::trimmed()
        if p.precision != 255 {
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
      comp if p.precision == 255 {
        off += args[p.arg].display(spare_view(&mut out, off))
      } else {
        mut float_fmt := FloatFormat::trimmed()
        if p.precision != 255 {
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
  emit(Fd::stderr(), out.as_str())
}

pub fn eprintln(comp fmt: str, args: ..) {
  mut total := 0usize
  comp for p in comp_pieces(fmt) {
    comp if p.is_arg {
      comp if p.precision == 255 {
        mut empty := [0u8; 0]
        total += args[p.arg].display(&mut empty[..])
      } else {
        mut empty := [0u8; 0]
        mut float_fmt := FloatFormat::trimmed()
        if p.precision != 255 {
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
      comp if p.precision == 255 {
        off += args[p.arg].display(spare_view(&mut out, off))
      } else {
        mut float_fmt := FloatFormat::trimmed()
        if p.precision != 255 {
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
  out.push_str("\n")
  emit(Fd::stderr(), out.as_str())
}
