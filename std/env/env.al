// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// The environment the process inherited. `env` answers the raw bytes
// the platform stored for a name, and `var` checks them as UTF-8
// first. A variable that holds no bytes is still set: `env` says
// `Some` of an empty vector.

#[when(target.os != "windows")]
use std::sys::environ::environ_entry
use std::sys::raw::cstr_len

#[when(target.os != "windows")] {
  // The bytes of entry `index`; the scan below walks them by pointer.
  fn entry_bytes(entry: *u8) -> &[u8] {
    n := unsafe { cstr_len(entry) }
    ret unsafe { slice_from_parts(&*entry, n) }
  }

  fn name_matches(entry: &[u8], name: &[u8], split: usize) -> bool {
    if split != name.len() {
      ret false
    }
    mut at := 0usize
    while at < split {
      if entry[at] != name[at] {
        ret false
      }
      at = at + 1
    }
    ret true
  }

  fn lookup(name: &[u8]) -> Option<Vec<u8>> {
    mut index := 0i64
    loop {
      entry := unsafe { environ_entry(index) }
      if entry as usize == 0 {
        ret Option::None
      }
      bytes := entry_bytes(entry)
      // The '=' splitting the name from the value; a NUL ends the
      // entry without one.
      mut split := 0usize
      while split < bytes.len() && bytes[split] != 61u8 {
        split = split + 1
      }
      if split < bytes.len() && name_matches(bytes, name, split) {
        mut value := Vec::<u8>::new()
        mut inner := split + 1
        while inner < bytes.len() {
          value.push(bytes[inner])
          inner = inner + 1
        }
        ret Option::Some(value)
      }
      index = index + 1
    }
  }
}

#[when(target.os == "windows")] {
  // The platform compares the names case-insensitively against its wide
  // block; the bytes that come back are UTF-8, the same contract the
  // unix arm answers.
  unsafe intrinsic fn environ_exists(name: &[u8]) -> i32

  unsafe intrinsic fn environ_value(name: &[u8]) -> &[u8]

  fn lookup(name: &[u8]) -> Option<Vec<u8>> {
    if unsafe { environ_exists(name) } != 1 {
      ret Option::None
    }
    bytes := unsafe { environ_value(name) }
    ret Option::Some(Vec::<u8>::from_slice(bytes))
  }
}

// The bytes of the variable called `name`, or `None` when it is not
// set. The bytes are the platform's own spelling: on Unix they are
// whatever the kernel stored; on Windows they are the UTF-8
// encoding of the wide value.
pub fn env(name: str) -> Option<Vec<u8>> {
  bytes := String::from(name).as_bytes()
  ret lookup(bytes)
}

// Why a variable did not arrive as text: it is not set, or its bytes
// are not UTF-8 (and here they are, so the caller can see them).
pub enum VarError {
  NotPresent,
  NotUnicode(Vec<u8>),
}

// The value of the variable called `name`, checked as UTF-8, or why
// it did not arrive as text.
pub fn var(name: str) -> Result<String, VarError> {
  match env(name) {
    Option::Some(bytes) => {
      match String::try_from_slice(bytes.as_slice()) {
        Result::Ok(text) => {
          ret Result::Ok(text)
        }
        Result::Err(_) => {
          ret Result::Err(VarError::NotUnicode(bytes))
        }
      }
    }
    Option::None => {
      ret Result::Err(VarError::NotPresent)
    }
  }
}

#[when(testing)] {
  #[test]
  fn set_variable_is_found() {
    match var("ALCY_STD_TEST_ENV") {
      Result::Ok(value) => {
        assert(value.as_str() == "alcy-std-test-value", "the value arrives as bytes")
      }
      Result::Err(_) => {
        panic("the test environment sets ALCY_STD_TEST_ENV")
      }
    }
  }

  #[test]
  fn unset_variable_is_missing() {
    match var("ALCY_STD_ENV_NOT_SET") {
      Result::Ok(_) => {
        panic("a missing variable has no value")
      }
      Result::Err(e) => {
        match e {
          VarError::NotPresent => {}
          VarError::NotUnicode(_) => {
            panic("a missing variable is not a unicode failure")
          }
        }
      }
    }
  }

  #[test]
  fn env_and_var_agree() {
    match env("ALCY_STD_TEST_ENV") {
      Option::Some(bytes) => {
        assert(bytes.len() == 19, "alcy-std-test-value is 19 bytes")
      }
      Option::None => {
        panic("the test environment sets ALCY_STD_TEST_ENV")
      }
    }
  }

  fn assert(ok: bool, what: str) {
    if !ok {
      panic(what)
    }
  }
}
