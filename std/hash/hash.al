// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// `alcy/std/hash`: hashing as a capability.
//
// A hash is the digest the default algorithm computes for a value.
// It summarizes bytes without claiming anything about equality, so a
// caller that uses hashes to identify buckets asks for `Hash + Eq`:
// equal keys must hash equal for such a table to find a slot by hashing
// first and comparing only inside the probe chain.
// The digest is `HashDigest`: implementation-defined, ephemeral, and
// free to change between hashing designs without changing this spec.
// The pinned alternative is `Xxh3Digest`, seed zero against the
// published vectors, for digests that must survive being stored.

use package::mix::mix64
use package::xxh3::xxh3_64

// The digest `Hash` answers: the ephemeral summary a table indexes
// by. Nothing persists one; `Xxh3Digest` is the stable spelling.
pub struct HashDigest {
  bits: u64,
}

impl HashDigest {
  pub fn from_bits(bits: u64) -> HashDigest {
    ret HashDigest { bits: bits }
  }

  pub fn bits(self: &Self) -> u64 {
    ret self.bits
  }
}

impl PartialEq for HashDigest {
  fn eq(self: &Self, other: &Self) -> bool {
    ret self.bits == other.bits
  }
}

impl Eq for HashDigest {
}

// The digest xxh3 pins: seed zero, published vectors, stable across
// implementations. `into_hash` crosses to the ephemeral form in the
// one direction that cannot be mistaken for stability.
pub struct Xxh3Digest {
  bits: u64,
}

impl Xxh3Digest {
  pub fn from_bits(bits: u64) -> Xxh3Digest {
    ret Xxh3Digest { bits: bits }
  }

  pub fn to_bits(self: &Self) -> u64 {
    ret self.bits
  }

  pub fn into_hash(self: Self) -> HashDigest {
    ret HashDigest { bits: self.bits }
  }
}

impl PartialEq for Xxh3Digest {
  fn eq(self: &Self, other: &Self) -> bool {
    ret self.bits == other.bits
  }
}

impl Eq for Xxh3Digest {
}

pub spec Hash {
  fn hash(self: &Self) -> HashDigest
}

impl Hash for str {
  fn hash(self: &Self) -> HashDigest {
    ret xxh3_64(str_bytes(*self)).into_hash()
  }
}

// The owned string hashes through its bytes, like `str` does, so the
// two views of the same bytes produce the same digest.
impl Hash for String {
  fn hash(self: &Self) -> HashDigest {
    ret self.as_str().hash()
  }
}

// The integer spellings mix their bits, so two neighbouring keys do
// not land in the same run of slots. Each width casts to u64 before
// mixing; signed values keep their bit pattern through the cast.
impl Hash for i8 {
  fn hash(self: &Self) -> HashDigest {
    ret mix64(*self as u64)
  }
}

impl Hash for i16 {
  fn hash(self: &Self) -> HashDigest {
    ret mix64(*self as u64)
  }
}

impl Hash for i32 {
  fn hash(self: &Self) -> HashDigest {
    ret mix64(*self as u64)
  }
}

impl Hash for i64 {
  fn hash(self: &Self) -> HashDigest {
    ret mix64(*self as u64)
  }
}

impl Hash for u8 {
  fn hash(self: &Self) -> HashDigest {
    ret mix64(*self as u64)
  }
}

impl Hash for u16 {
  fn hash(self: &Self) -> HashDigest {
    ret mix64(*self as u64)
  }
}

impl Hash for u32 {
  fn hash(self: &Self) -> HashDigest {
    ret mix64(*self as u64)
  }
}

impl Hash for u64 {
  fn hash(self: &Self) -> HashDigest {
    ret mix64(*self)
  }
}

impl Hash for isize {
  fn hash(self: &Self) -> HashDigest {
    ret mix64(*self as u64)
  }
}

impl Hash for usize {
  fn hash(self: &Self) -> HashDigest {
    ret mix64(*self as u64)
  }
}

// A digest is useful without equality: this type deliberately omits
// `Eq`, which the separated spec allows.
struct DigestOnly {
  value: u64,
}

impl Hash for DigestOnly {
  fn hash(self: &Self) -> HashDigest {
    ret HashDigest::from_bits(self.value)
  }
}

impl Hash for Vec<u8> {
  fn hash(self: &Self) -> HashDigest {
    ret xxh3_64(self.as_slice()).into_hash()
  }
}

#[when(testing)] {
  #[test]
  fn digest_needs_no_equality() {
    d := DigestOnly { value: 7 }
    assert(d.hash().bits() == 7, "a value can be hashed without comparing equal")
  }

  #[test]
  fn text_hash_matches_xxh3_digest() {
    assert("abc".hash() == xxh3_64(str_bytes("abc")).into_hash(), "the impl uses the byte digest")
  }

  #[test]
  fn integer_hashes_are_distinct_and_stable() {
    assert(1u64.hash() != 2u64.hash(), "neighbouring keys differ")
    assert(1i32.hash() == 1i32.hash(), "a value has one digest")
    assert(1usize.hash() == 1usize.hash(), "the word width has a hash")
  }

  fn assert(ok: bool, what: str) {
    if !ok {
      panic(what)
    }
  }
}
