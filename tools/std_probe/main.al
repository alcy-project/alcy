// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// A program that walks the standard library the way a caller does: a
// call into every package's surface, lowered as a program's call graph
// lowers. The library's own checks answer for the sources it holds;
// this one answers for the paths a program takes through them, on
// every target the toolchain defaults to. The compile is the test.

use std::sys::error::from_errno

#[when(
  target.os == "linux" &&
  (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
)]
use std::arch::syscall::SYS_READ

#[when(
  target.os == "linux" &&
  (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
)]
use std::arch::syscall::syscall1

#[when(
  target.os == "linux" &&
  (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
)]
fn arch_answers() -> i64 {
  ret unsafe { syscall1(SYS_READ, 0i64) }
}

#[when(
  target.os != "linux" ||
  !(
    target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64"
  )
)]
fn arch_answers() -> i64 {
  ret 0
}

fn main() -> i32 {
  // core and alloc: a vector grows, a box holds.
  mut v := Vec::<u8>::new()
  v.push(7u8)
  if v.len() != 1usize {
    ret 1
  }
  boxed := Box::<i32>::new(9i32)
  _ := boxed
  // sort: an ordering rearranges.
  mut xs := Vec::<i32>::new()
  xs.push(3i32)
  xs.push(1i32)
  xs.push(2i32)
  sort(xs.as_mut_slice())
  if xs[0] != 1i32 || xs[2] != 3i32 {
    ret 3
  }
  // text and unicode: bytes count, normalization and segmentation
  // answer.
  s := String::from("hello")
  if s.len_bytes() != 5usize {
    ret 4
  }
  if !is_nfc("hello") {
    ret 5
  }
  if grapheme_count("hé") != 2usize {
    ret 6
  }
  // fmt: a format answers a string.
  out := format("{}+{}", 2, 3)
  if out.len_bytes() != 3usize {
    ret 7
  }
  // collections: a map remembers.
  mut m := HashMap::<i32, i32>::new()
  _ := m.insert(1i32, 10i32)
  got := match m.get(&1i32) {
    Option::Some(n) => *n,
    Option::None => ret 8,
  }
  if got != 10i32 {
    ret 9
  }
  // sys: an error keeps its number.
  if from_errno(13).or_panic("a reported errno is never zero").code() != 13i32 {
    ret 10
  }
  // path: a name survives the round trip to the platform's units.
  p := Path::from_str("/tmp/alcy_std_probe.bin")
  if p.encoded_bytes().len() == 0usize {
    ret 11
  }
  // io: the file surface answers. Where the target carries no file
  // io the calls panic, and a run would see that; the compile is the
  // part this walks.
  data := [71u8, 111u8]
  if write_file_bytes(&p, data.as_slice()).is_err() {
    ret 12
  }
  if read_file_bytes(&p).is_err() {
    ret 13
  }
  if sync_file(&p).is_err() {
    ret 14
  }
  if sync_file_data(&p).is_err() {
    ret 15
  }
  // mmap: the mapping surface answers, spelled the way the caller
  // that caught the last one spells it - a map, the bytes through a
  // view, a write, and the flush.
  match MmapMut::map(&p) {
    Result::Ok(mut mapped) => {
      bytes := mapped.as_mut_slice()
      if bytes.len() != 0usize {
        bytes[0] = 71u8
      }
      if mapped.flush().is_err() {
        ret 16
      }
    }
    Result::Err(_) => {},
  }
  match Mmap::map(&p) {
    Result::Ok(mapped) => {
      if mapped.len() != 0usize {
        if mapped.as_slice()[0] != 71u8 {
          ret 17
        }
      }
    }
    Result::Err(_) => {},
  }
  // arch: the raw syscall surface answers where the host spells it.
  if arch_answers() < 0i64 {
    ret 18
  }
  ret 0
}
