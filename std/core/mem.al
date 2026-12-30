// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// `alcy/std/core`: memory and the size of a type.

// A value whose bytes can be copied to a new place and used there.
// The witness is structural: primitives, shared references and
// aggregates of copyable fields are copyable; a destructor, an
// anchor, or an exclusive reference takes it away. The compiler owns
// the spec, so no `impl` may name it.
pub intrinsic spec Copy {
}

// A value whose all-zero bytes spell a valid value. The witness is
// the set of primitives whose representation the compiler knows:
// bool, the integer and float widths, char and rune. A reference,
// an enum or a user type cannot be filled with zeros safely.
pub intrinsic spec Zeroable {
}

// Copies `n_bytes` bytes from `src` to `dst`. The count is bytes,
// unlike `memset`'s element count, and both sides are raw bytes, so
// no element type can blur the unit.
pub unsafe intrinsic fn memcopy_bytes(dst: *mut u8, src: *u8, n_bytes: usize)

// Fills `count` elements of uninitialized storage with `byte`. The
// caller must ensure the bytes spell valid T values before reading
// them through `uninit_assume`, the same contract `alloc` carries.
pub unsafe intrinsic fn memset<T>(dst: &mut MaybeUninit<T>, byte: u8, count: usize)

// Raw pointer offset. The count is signed so one spelling moves both
// ways, and the result is in bounds exactly when the caller keeps it
// within the buffer the pointer names.
pub unsafe intrinsic fn ptr_offset<T>(ptr: *T, count: isize) -> *T

pub unsafe intrinsic fn ptr_offset_mut<T>(ptr: *mut T, count: isize) -> *mut T

// Exchanges the values two places hold. Both referents stay
// initialized throughout: the exchange is one copy through a
// temporary, never a move out that would leave a place uninitialized.
// This is how a container replaces its buffer field and keeps the old
// one to release, since moving a value out of a field behind `&mut
// self` is refused exactly as Rust refuses it.
pub unsafe intrinsic fn swap<T>(a: &mut T, b: &mut T)

// Writes `value` into the place and hands back the value it held. The
// two-in-one a field update owes when the old value is still owned:
// `old := replace(&mut self.block, fresh)` consumes neither side, so
// the field is never uninitialized between the statements.
pub fn replace<T>(place: &mut T, value: T) -> T {
  mut old := value
  unsafe { swap(place, &mut old) }
  ret old
}

pub intrinsic fn panic(msg: str) -> !;

// Checks `cond` and panics with `msg` when it does not hold. The
// build's `asserts` profile key gates the check: with asserts off
// the call expands to nothing and neither argument is evaluated, so
// the condition and message belong in expressions that are safe to
// skip.
pub intrinsic fn debug_assert(cond: bool, msg: str)

// Ends the path with the target's trap instruction. The spelling
// for a stated unreachable: reaching it is a bug the program
// declares impossible, and undefined behavior is never the answer.
pub intrinsic fn trap() -> !;

// The source position of the call site: the file's name as the
// build knows it, and the 1-based line and column within it.
pub intrinsic fn file() -> str

pub intrinsic fn line() -> usize

pub intrinsic fn column() -> usize

pub intrinsic fn size_of<T>() -> usize

pub intrinsic fn align_of<T>() -> usize

// Runs the value's destructor in place. The caller guarantees the
// value behind `p` is initialized and owns what it holds; the value is
// consumed, so the caller must not read it again.
pub unsafe intrinsic fn drop_in_place<T>(p: &mut T)

// Reads the value at `p` and leaves the place uninitialized. The
// caller owns the result and must not use or end `p` again.
pub unsafe intrinsic fn read<T>(p: *T) -> T

// The explicitly wrapping forms of `+`, `-`, and `*`: the result is
// the mathematical one reduced modulo 2^N, whatever the build's
// overflow policy is. A hash that relies on the wrap says so through
// these.
pub intrinsic fn wrapping_add<T>(a: T, b: T) -> T

pub intrinsic fn wrapping_sub<T>(a: T, b: T) -> T

pub intrinsic fn wrapping_mul<T>(a: T, b: T) -> T

// A module's own tests: `#[when(testing)]` keeps them out of a build,
// and `alcy test` gathers the `#[test] fn`s into a driver that runs them.
#[when(testing)] {
  struct WithUnit {
    tag: u8,
    unit: (),
  }

  #[test]
  fn byte_holds_one_byte() {
    assert(size_of::<u8>() == 1, "the unit of size is the byte")
  }

  #[test]
  fn i32_holds_four_bytes() {
    assert(size_of::<i32>() == 4, "four bytes, as the width says")
  }

  #[test]
  fn i64_holds_twice_i32() {
    assert(size_of::<i64>() == 2 * size_of::<i32>(), "the wider integer is twice as wide")
  }

  #[test]
  fn array_holds_all_elements() {
    assert(size_of::<[i32; 3]>() == 3 * size_of::<i32>(), "three elements, three times the element")
  }

  #[test]
  fn i32_sits_on_four_byte_boundary() {
    assert(align_of::<i32>() == 4, "the alignment matches the width")
  }

  #[test]
  fn byte_sits_on_one_byte_boundary() {
    assert(align_of::<u8>() == 1, "a byte needs no padding")
  }

  #[test]
  fn wrapping_add_rolls_byte_over() {
    assert(wrapping_add(u8::MAX, 1u8) == 0u8, "the sum is taken modulo 256")
  }

  #[test]
  fn wrapping_sub_rolls_byte_under() {
    assert(wrapping_sub(0u8, 1u8) == u8::MAX, "the difference is taken modulo 256")
  }

  #[test]
  fn wrapping_mul_keeps_low_byte() {
    assert(wrapping_mul(200u8, 2u8) == 144u8, "the product is taken modulo 256")
  }

  #[test]
  fn wrapping_add_rolls_i32_to_minimum() {
    assert(
      wrapping_add(i32::MAX, 1i32) == i32::MIN,
      "one past the maximum is the minimum",
    )
  }

  #[test]
  fn wrapping_add_no_overflow_is_addition() {
    assert(wrapping_add(2u8, 3u8) == 5u8, "no wrap happens below the limit")
  }

  #[test]
  fn unit_takes_no_room() {
    assert(size_of::<()>() == 0, "the unit value is zero bytes wide")
    assert(size_of::<[(); 4]>() == 0, "four unit values are still no bytes")
    assert(align_of::<()>() == 1, "a zero-byte value needs no boundary")
  }

  #[test]
  fn unit_moves_through_option() {
    mut o := Option::<()>::Some(())
    match o {
      Option::Some(_) => {}
      Option::None => {
        panic("the unit value was present")
      }
    }
  }

  #[test]
  fn unit_field_takes_no_room() {
    mut s := WithUnit { tag: 7, unit: () }
    s.unit = ()
    assert(s.tag == 7, "the field beside the unit keeps its value")
    assert(size_of::<WithUnit>() == 1, "the unit field adds no bytes")
  }

  fn assert(ok: bool, what: str) {
    if !ok {
      panic(what)
    }
  }
}
