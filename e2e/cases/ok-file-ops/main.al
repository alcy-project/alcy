// The directory-level file operations: creating a directory, moving a
// path over another, cutting a file to a length, asking what a path
// names, and taking both removals back off.

fn main() -> i32 {
  dir := Path::from_str("alcy-file-ops")
  file := Path::from_str("alcy-file-ops/inner.txt")
  moved := Path::from_str("alcy-file-ops/moved.txt")

  if exists(&dir) {
    ret 1
  }
  if create_dir(&dir).is_err() {
    ret 2
  }
  if !exists(&dir) {
    ret 3
  }
  bytes := [0x61u8, 0x62u8, 0x63u8, 0x64u8]
  if write_file_bytes(&file, bytes.as_slice()).is_err() {
    ret 4
  }
  if rename(&file, &moved).is_err() {
    ret 5
  }
  if exists(&file) {
    ret 6
  }
  if set_len(&moved, 2u64).is_err() {
    ret 7
  }
  match metadata(&moved) {
    Result::Ok(meta) => {
      if meta.size() != 2u64 {
        ret 8
      }
      if !meta.is_file() {
        ret 9
      }
      if meta.modified().is_none() {
        ret 10
      }
    }
    Result::Err(_) => {
      ret 11
    }
  }
  match metadata(&dir) {
    Result::Ok(meta) => {
      if !meta.is_dir() {
        ret 12
      }
    }
    Result::Err(_) => {
      ret 13
    }
  }
  missing := Path::from_str("alcy-file-ops/nothing.txt")
  if exists(&missing) {
    ret 14
  }
  if remove_file(&missing).is_ok() {
    ret 15
  }
  if remove_file(&moved).is_err() {
    ret 16
  }
  if exists(&moved) {
    ret 17
  }
  if remove_dir(&dir).is_err() {
    ret 18
  }
  if exists(&dir) {
    ret 19
  }
  ret 0
}
