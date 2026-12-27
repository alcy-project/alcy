// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Generates ten thousand i64s from a fixed seed (splitmix64), sorts
// them, and prints one fold over the sorted sequence. The expected
// output is pinned in benchmarks/suites/program.toml; a change to the
// generator, the sort, or the fold must change both together.
//
// The input is generated in memory: nothing about the run depends on
// the filesystem beyond reading this source.

use std::core::mem::wrapping_add
use std::core::mem::wrapping_mul

fn main() {
  mut state := 0x243f6a8885a308d3u64
  mut v := Vec::<i64>::with_capacity(10000)
  mut i := 0usize
  while i < 10000 {
    state = wrapping_add(state, 0x9e3779b97f4a7c15u64)
    mut z := state
    z = wrapping_mul(z ^ (z >> 30u64), 0xbf58476d1ce4e5b9u64)
    z = wrapping_mul(z ^ (z >> 27u64), 0x94d049bb133111ebu64)
    z = z ^ (z >> 31u64)
    v.push(z as i64)
    i = i + 1
  }
  v.sort()
  mut h := 0xcbf29ce484222325u64
  mut j := 0usize
  while j < v.len() {
    h = wrapping_mul(h ^ (v[j] as u64), 0x100000001b3u64)
    j = j + 1
  }
  println("checksum={}", h)
}
