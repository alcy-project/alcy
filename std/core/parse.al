// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// `alcy/std/core`: reading a value out of its text.

// Why a text did not read as a number: it was empty, a byte in it
// is not a digit (the offset rides along), the magnitude overflows
// the type, or - floats only - the digits pass what exact parsing
// needs.
pub enum ParseError {
  Empty,
  InvalidDigit(usize),
  Overflow,
  MagnitudeTooLarge,
}

// A type that can be read from its decimal text. The member is an
// associated function, so the bound `T: Parse` is nameable
// and the call reads from the type: `i64::parse(text)`,
// `T::parse(text)`, `text.parse::<i64>()`.
pub spec Parse {
  fn parse(text: str) -> Result<Self, ParseError>
}

// The same read, refusing silently: `None` for every failure above.
pub fn parse_opt<T: Parse>(text: str) -> Option<T> {
  match T::parse(text) {
    Result::Ok(v) => {
      ret Option::Some(v)
    }
    Result::Err(_) => {
      ret Option::None
    }
  }
}

// Parses a decimal integer with an optional leading `+` or `-`.
// `Empty`, `InvalidDigit` or `Overflow` when the bytes are not a
// number or the magnitude overflows `i64`, so no wrap is read as a
// value.
impl Parse for i64 {
  fn parse(text: str) -> Result<i64, ParseError> {
    n := str_len(text)
    if n == 0 {
      ret Result::Err(ParseError::Empty)
    }
    mut i := 0 as usize
    mut negative := false
    b := str_byte(text, 0)
    if b == 0x2du8 {
      negative = true
      i = 1
    } else if b == 0x2bu8 {
      i = 1
    }
    if i >= n {
      ret Result::Err(ParseError::InvalidDigit(i))
    }
    mut limit := i64::MAX as u64
    if negative {
      limit = i64::MAX as u64 + 1u64
    }
    mut value := 0u64
    while i < n {
      d := str_byte(text, i)
      if d < 0x30u8 || d > 0x39u8 {
        ret Result::Err(ParseError::InvalidDigit(i))
      }
      digit := (d - 0x30u8) as u64
      if value > (limit - digit) / 10u64 {
        ret Result::Err(ParseError::Overflow)
      }
      value = value * 10u64 + digit
      i = i + 1
    }
    if negative {
      if value == i64::MAX as u64 + 1u64 {
        ret Result::Ok(i64::MIN)
      }
      ret Result::Ok(0i64 - (value as i64))
    }
    ret Result::Ok(value as i64)
  }
}

// Parses a decimal integer that must also fit `i32`.
impl Parse for i32 {
  fn parse(text: str) -> Result<i32, ParseError> {
    match i64::parse(text) {
      Result::Ok(v) => {
        if v < i32::MIN as i64 || v > i32::MAX as i64 {
          ret Result::Err(ParseError::Overflow)
        }
        ret Result::Ok(v as i32)
      }
      Result::Err(e) => {
        ret Result::Err(e)
      }
    }
  }
}

// Parses an unsigned decimal integer, with an optional leading `+`.
// `Empty`, `InvalidDigit` or `Overflow` when the bytes are not a
// number or the magnitude overflows `u64`.
impl Parse for u64 {
  fn parse(text: str) -> Result<u64, ParseError> {
    n := str_len(text)
    if n == 0 {
      ret Result::Err(ParseError::Empty)
    }
    mut i := 0 as usize
    if str_byte(text, 0) == 0x2bu8 {
      i = 1
    }
    if i >= n {
      ret Result::Err(ParseError::InvalidDigit(i))
    }
    mut value := 0u64
    while i < n {
      d := str_byte(text, i)
      if d < 0x30u8 || d > 0x39u8 {
        ret Result::Err(ParseError::InvalidDigit(i))
      }
      digit := (d - 0x30u8) as u64
      if value > (u64::MAX - digit) / 10u64 {
        ret Result::Err(ParseError::Overflow)
      }
      value = value * 10u64 + digit
      i = i + 1
    }
    ret Result::Ok(value)
  }
}

// Parses a decimal integer that must also fit `u32`.
impl Parse for u32 {
  fn parse(text: str) -> Result<u32, ParseError> {
    match u64::parse(text) {
      Result::Ok(v) => {
        if v > u32::MAX as u64 {
          ret Result::Err(ParseError::Overflow)
        }
        ret Result::Ok(v as u32)
      }
      Result::Err(e) => {
        ret Result::Err(e)
      }
    }
  }
}

// The pointer-width spelling of the unsigned integer: `usize` is its
// own type with the fixed width beside it, so its sign side and its
// range text bound both move with the target. The bound matches what
// the target's fixed width accepts: u32 on a 32-bit target, u64 on a
// 64-bit one.
impl Parse for usize {
  fn parse(text: str) -> Result<usize, ParseError> {
    if size_of::<usize>() == 4 {
      match u32::parse(text) {
        Result::Ok(v) => {
          ret Result::Ok(v as usize)
        }
        Result::Err(e) => {
          ret Result::Err(e)
        }
      }
    }
    match u64::parse(text) {
      Result::Ok(v) => {
        ret Result::Ok(v as usize)
      }
      Result::Err(e) => {
        ret Result::Err(e)
      }
    }
  }
}

// The pointer-width spelling of the signed integer, handled the same
// way as its unsigned twin.
impl Parse for isize {
  fn parse(text: str) -> Result<isize, ParseError> {
    if size_of::<isize>() == 4 {
      match i32::parse(text) {
        Result::Ok(v) => {
          ret Result::Ok(v as isize)
        }
        Result::Err(e) => {
          ret Result::Err(e)
        }
      }
    }
    match i64::parse(text) {
      Result::Ok(v) => {
        ret Result::Ok(v as isize)
      }
      Result::Err(e) => {
        ret Result::Err(e)
      }
    }
  }
}

// The count of bits a value needs: 0 for zero, one past the index of
// its highest set bit otherwise.
fn u64_bit_count(value: u64) -> i32 {
  mut count := 0i32
  mut rest := value
  while rest != 0u64 {
    rest = rest >> 1u64
    count = count + 1i32
  }
  ret count
}

// `mant * 2^exponent`, moving the binary point only. A power of two of
// either sign is exact, so the significand keeps the bits rounding chose.
fn times_power_of_two(mant: u64, exponent: i32) -> f64 {
  ret scale_by_power_of_two(mant as f64, exponent)
}

// The same scaling for a value that already carries its quotient.
fn scale_by_power_of_two(base: f64, exponent: i32) -> f64 {
  mut value := base
  mut e := exponent
  while e > 0i32 {
    value = value * 2.0f64
    e = e - 1i32
  }
  while e < 0i32 {
    value = value / 2.0f64
    e = e + 1i32
  }
  ret value
}

// Negation that keeps the sign of a zero, so `"-0.0"` reads as the
// literal does.
fn apply_sign(value: f64, negative: bool) -> f64 {
  if !negative {
    ret value
  }
  ret value * (0.0f64 - 1.0f64)
}

// Parses a decimal floating point number with an optional sign,
// fractional part and exponent, the spelling a float literal takes, so
// the exponent form the formatter writes reads back. `Empty`,
// `InvalidDigit` or `MagnitudeTooLarge` when the bytes are not a
// number, when the exponent is empty, or when the digits and the
// fives the decimal places and the exponent need pass what a `u64`
// holds; a magnitude past that budget is refused rather than read
// approximately. Otherwise the result is the nearest `f64` to the
// written decimal, so text and a literal of the same digits agree bit
// for bit.
impl Parse for f64 {
  fn parse(text: str) -> Result<f64, ParseError> {
    n := str_len(text)
    if n == 0 {
      ret Result::Err(ParseError::Empty)
    }
    mut i := 0 as usize
    mut negative := false
    b := str_byte(text, 0)
    if b == 0x2du8 {
      negative = true
      i = 1
    } else if b == 0x2bu8 {
      i = 1
    }
    if i >= n {
      ret Result::Err(ParseError::InvalidDigit(i))
    }
    mut numerator := 0u64
    mut scale := 1u64
    mut binary_power := 0i32
    mut seen := false
    mut point := false
    while i < n {
      d := str_byte(text, i)
      if d == 0x2eu8 {
        if point {
          ret Result::Err(ParseError::InvalidDigit(i))
        }
        point = true
        i = i + 1
        continue
      }
      if d == 0x65u8 || d == 0x45u8 {
        break
      }
      if d < 0x30u8 || d > 0x39u8 {
        ret Result::Err(ParseError::InvalidDigit(i))
      }
      digit := (d - 0x30u8) as u64
      if numerator > (u64::MAX - digit) / 10u64 {
        ret Result::Err(ParseError::MagnitudeTooLarge)
      }
      numerator = numerator * 10u64 + digit
      if point {
        // A decimal place divides by ten: a factor of five into the
        // scale, and the twos onto the binary exponent, which a power of
        // two carries exactly. A `u64` holds five twenty-seven times,
        // against ten nineteen.
        if scale > 3689348814741910323u64 {
          ret Result::Err(ParseError::MagnitudeTooLarge)
        }
        scale = scale * 5u64
        binary_power = binary_power - 1i32
      }
      seen = true
      i = i + 1
    }
    if !seen {
      ret Result::Err(ParseError::InvalidDigit(i))
    }
    // An exponent moves the binary point the digits settle, so the
    // quotient below scales the digits once, the same way a fraction
    // does. Its magnitude is bounded first, which keeps the scaling
    // loop short whatever the text asks for.
    mut power := 0i32
    mut power_negative := false
    if i < n {
      i = i + 1
      if i < n {
        s := str_byte(text, i)
        if s == 0x2du8 {
          power_negative = true
          i = i + 1
        } else if s == 0x2bu8 {
          i = i + 1
        }
      }
      mut digits := 0
      while i < n {
        d := str_byte(text, i)
        if d < 0x30u8 || d > 0x39u8 {
          ret Result::Err(ParseError::InvalidDigit(i))
        }
        if power > 4096i32 {
          ret Result::Err(ParseError::MagnitudeTooLarge)
        }
        power = power * 10i32 + ((d - 0x30u8) as i32)
        digits = digits + 1
        i = i + 1
      }
      if digits == 0 {
        ret Result::Err(ParseError::InvalidDigit(i))
      }
      if power_negative {
        power = 0i32 - power
      }
    }
    if numerator == 0u64 {
      ret Result::Ok(apply_sign(0.0f64, negative))
    }
    // A power folds into the numerator or the scale as many factors of
    // five as it asks for, which a `u64` holds longer than factors of
    // ten, and the twos ride the binary exponent, where scaling is exact.
    while power > 0i32 {
      if numerator > 3689348814741910323u64 {
        ret Result::Err(ParseError::MagnitudeTooLarge)
      }
      numerator = numerator * 5u64
      binary_power = binary_power + 1i32
      power = power - 1i32
    }
    while power < 0i32 {
      if scale > 3689348814741910323u64 {
        ret Result::Err(ParseError::MagnitudeTooLarge)
      }
      scale = scale * 5u64
      binary_power = binary_power - 1i32
      power = power + 1i32
    }
    // A numerator and a scale the significand holds exactly are divided
    // once, and IEEE division of two exact operands is the nearest value
    // already.
    if numerator <= 9007199254740992u64 && scale <= 9007199254740992u64 {
      quotient := scale_by_power_of_two((numerator as f64) / (scale as f64), binary_power)
      ret Result::Ok(apply_sign(quotient, negative))
    }
    // A longer numerator needs the quotient's bits: converting the
    // integer part and the fraction apart rounds twice, and
    // `"0.9876543210987654321"` then lands one step from the literal.
    // The significand is assembled here with exact integer arithmetic
    // and rounded once, to nearest and to even on a tie.
    mut mantissa := numerator / scale
    mut remainder := numerator % scale
    mut exponent := 0i32
    mut sticky := false
    while u64_bit_count(mantissa) > 54i32 {
      if (mantissa & 1u64) != 0u64 {
        sticky = true
      }
      mantissa = mantissa >> 1u64
      exponent = exponent + 1i32
    }
    while u64_bit_count(mantissa) < 54i32 && remainder != 0u64 {
      // Doubling the remainder can pass 2^64, which the carry reads: the
      // fraction stays below one, so the wrapped subtraction lands right.
      carry := (remainder >> 63u64) != 0u64
      remainder = remainder << 1u64
      bit := carry || remainder >= scale
      if bit {
        remainder = wrapping_sub(remainder, scale)
      }
      mantissa = mantissa << 1u64
      if bit {
        mantissa = mantissa | 1u64
      }
      exponent = exponent - 1i32
    }
    if remainder != 0u64 {
      sticky = true
    }
    if u64_bit_count(mantissa) == 54i32 {
      // One guard bit plus the sticky tail; a tie goes to the even
      // significand.
      mut kept := mantissa >> 1u64
      if (mantissa & 1u64) != 0u64 && (sticky || (kept & 1u64) != 0u64) {
        kept = kept + 1u64
      }
      mantissa = kept
      exponent = exponent + 1i32
    }
    ret Result::Ok(apply_sign(times_power_of_two(mantissa, exponent + binary_power), negative))
  }
}

// A module's own tests: `#[when(testing)]` keeps them out of a build,
// and `alcy test` gathers the `#[test] fn`s into a driver that runs them.
#[when(testing)] {
  #[test]
  fn integer_reads_decimal_text() {
    assert(
      i64::parse("42").or_panic("42 is a number") == 42i64,
      "two digits read as twenty-two plus twenty",
    )
    assert(
      i64::parse("7").or_panic("7 is a number") == 7i64,
      "a single digit reads on its own",
    )
  }

  #[test]
  fn leading_plus_is_read_and_not_counted() {
    assert(
      i64::parse("+42").or_panic("+42 is a number") == 42i64,
      "the sign is not a digit",
    )
  }

  #[test]
  fn leading_minus_makes_negative() {
    assert(
      i64::parse("-42").or_panic("-42 is a number") == 0i64 - 42i64,
      "the sign applies to the magnitude",
    )
  }

  #[test]
  fn zero_reads_as_zero() {
    assert(i64::parse("0").or_panic("0 is a number") == 0i64, "one zero digit")
    assert(
      i64::parse("-0").or_panic("-0 is a number") == 0i64,
      "a signed zero is still zero",
    )
  }

  #[test]
  fn leading_zeros_keep_value() {
    assert(
      i64::parse("007").or_panic("007 is a number") == 7i64,
      "the zeros add no magnitude",
    )
  }

  #[test]
  fn empty_text_is_not_number() {
    assert(i64::parse("").is_err(), "there is no digit to read")
  }

  #[test]
  fn bare_sign_is_not_number() {
    assert(i64::parse("+").is_err(), "a plus with no digits is not a number")
    assert(i64::parse("-").is_err(), "and neither is a minus")
  }

  #[test]
  fn letter_among_digits_is_rejected() {
    assert(i64::parse("4a").is_err(), "the trailing letter is not a digit")
    assert(i64::parse("a4").is_err(), "and the leading one is not either")
  }

  #[test]
  fn space_among_digits_is_rejected() {
    assert(i64::parse(" 42").is_err(), "a leading space is not a digit")
    assert(i64::parse("42 ").is_err(), "and neither is a trailing one")
  }

  #[test]
  fn largest_i64_reads_back() {
    assert(
      i64::parse("9223372036854775807").or_panic("the maximum is a number") == i64::MAX,
      "every digit of the maximum is read",
    )
  }

  #[test]
  fn smallest_i64_reads_back() {
    assert(
      i64::parse("-9223372036854775808").or_panic("the minimum is a number") == i64::MIN,
      "the magnitude of the minimum is one past the maximum",
    )
  }

  #[test]
  fn one_past_largest_i64_is_rejected() {
    assert(
      i64::parse("9223372036854775808").is_err(),
      "the magnitude overflows, so no value is read",
    )
  }

  #[test]
  fn one_below_smallest_i64_is_rejected() {
    assert(i64::parse("-9223372036854775809").is_err(), "the magnitude overflows by one")
  }

  #[test]
  fn i32_reads_within_bounds() {
    assert(
      i32::parse("2147483647").or_panic("the maximum fits") == i32::MAX,
      "the maximum",
    )
    assert(
      i32::parse("-2147483648").or_panic("the minimum fits") == i32::MIN,
      "the minimum",
    )
  }

  #[test]
  fn i32_rejects_i64_only_values() {
    assert(i32::parse("2147483648").is_err(), "one past the i32 maximum")
    assert(i32::parse("-2147483649").is_err(), "one below the i32 minimum")
  }

  #[test]
  fn u64_rejects_signed_text() {
    assert(u64::parse("-1").is_err(), "an unsigned reading has no negative half")
  }

  #[test]
  fn u64_reads_maximum() {
    assert(
      u64::parse("18446744073709551615").or_panic("the maximum fits") == u64::MAX,
      "every digit of the maximum is read",
    )
    assert(u64::parse("18446744073709551616").is_err(), "one past it overflows")
  }

  #[test]
  fn u32_rejects_u64_only_values() {
    assert(
      u32::parse("4294967295").or_panic("the maximum fits") == u32::MAX,
      "the maximum",
    )
    assert(u32::parse("4294967296").is_err(), "one past it overflows")
  }

  #[test]
  fn fraction_reads_text() {
    assert(
      f64::parse("1.5").or_panic("1.5 is a number") == 1.5f64,
      "the point separates the halves",
    )
  }

  #[test]
  fn float_without_point_reads_whole() {
    assert(
      f64::parse("42").or_panic("42 is a number") == 42.0f64,
      "the fraction may be left out",
    )
  }

  #[test]
  fn leading_point_reads_fraction() {
    assert(
      f64::parse(".5").or_panic(".5 is a number") == 0.5f64,
      "the digits before the point may be left out",
    )
  }

  #[test]
  fn trailing_point_reads_whole() {
    assert(
      f64::parse("5.").or_panic("5. is a number") == 5.0f64,
      "the digits after the point may be left out",
    )
  }

  #[test]
  fn second_point_is_rejected() {
    assert(f64::parse("1.2.3").is_err(), "a number carries one point")
  }

  #[test]
  fn point_alone_is_not_number() {
    assert(f64::parse(".").is_err(), "there is no digit around the point")
  }

  #[test]
  fn float_keeps_zero_sign() {
    zero := f64::parse("-0.0").or_panic("-0.0 is a number")
    assert(zero == 0.0f64, "the value is zero")
    assert(1.0f64 / zero < 0.0f64, "and the reciprocal is negative, so the sign survived")
  }

  #[test]
  fn exponent_is_read() {
    assert(
      f64::parse("1e10").or_panic("1e10 is a number") == 1e10f64,
      "the exponent form the formatter writes reads back",
    )
  }

  #[test]
  fn digits_past_significand_round_once() {
    assert(
      f64::parse("0.9876543210987654321")
        .or_panic("the fraction is a number") ==
        0.9876543210987654321f64,
      "text and a literal of the same digits agree bit for bit",
    )
  }

  #[test]
  fn long_fraction_reads_nearest_float() {
    assert(
      f64::parse("3.141592653589793238")
        .or_panic("the fraction is a number") ==
        3.141592653589793238f64,
      "the significand is assembled from the digits and rounded once, to nearest",
    )
  }

  #[test]
  fn float_past_numerator_is_rejected() {
    assert(
      f64::parse("99999999999999999999").is_err(),
      "twenty digits pass what the numerator holds",
    )
  }

  #[test]
  fn letter_among_float_digits_is_rejected() {
    assert(f64::parse("1.5x").is_err(), "the trailing letter is not a digit")
    assert(f64::parse("x1.5").is_err(), "and the leading one is not either")
  }

  #[test]
  fn parse_errors_name_the_failure() {
    match i64::parse("") {
      Result::Ok(_) => {
        panic("empty text is no number")
      }
      Result::Err(e) => {
        match e {
          ParseError::Empty => {}
          _ => {
            panic("empty text is Empty")
          }
        }
      }
    }
    match i64::parse("12x") {
      Result::Ok(_) => {
        panic("a letter is no digit")
      }
      Result::Err(e) => {
        match e {
          ParseError::InvalidDigit(at) => {
            assert(at == 2, "the offset names the letter")
          }
          _ => {
            panic("a letter is InvalidDigit")
          }
        }
      }
    }
    match i64::parse("9999999999999999999") {
      Result::Ok(_) => {
        panic("past the limit refuses")
      }
      Result::Err(e) => {
        match e {
          ParseError::Overflow => {}
          _ => {
            panic("overflow is Overflow")
          }
        }
      }
    }
  }

  fn assert(ok: bool, what: str) {
    if !ok {
      panic(what)
    }
  }
}
