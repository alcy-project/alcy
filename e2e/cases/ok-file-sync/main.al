// A write is visible to the reads of this process the moment it
// answers; the sync answers when the bytes survive the power going
// away. The case walks both calls and the file they left behind.
use std::io::file::read_file_bytes
use std::io::file::sync_file
use std::io::file::sync_file_data
use std::io::file::write_file_bytes
use std::path::prelude::Path

fn main() -> i32 {
  p := Path::from_str("/tmp/alcy_file_sync_e2e.bin")
  data := [1u8, 2u8, 3u8]
  if write_file_bytes(&p, data.as_slice()).is_err() {
    ret 1
  }
  if sync_file(&p).is_err() {
    ret 2
  }
  if sync_file_data(&p).is_err() {
    ret 3
  }
  match read_file_bytes(&p) {
    Result::Ok(bytes) => {
      if bytes.len() != 3usize || bytes[2] != 3u8 {
        ret 4
      }
      ret 0
    }
    Result::Err(_) => ret 5,
  }
}
