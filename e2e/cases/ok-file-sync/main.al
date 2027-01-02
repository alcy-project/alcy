// A write is visible to the reads of this process the moment it
// answers; the sync answers when the bytes survive the power going
// away. The case walks both calls and the file they left behind.

fn main() -> i32 {
  p := Path::from_str("alcy_file_sync_e2e.bin")
  data := [1u8, 2u8, 3u8]
  match write_file_bytes(&p, data.as_slice()) {
    Result::Ok(_) => {}
    Result::Err(e) => {
      println("write refused: errno {}", e.code())
      ret 1
    }
  }
  match sync_file(&p) {
    Result::Ok(_) => {}
    Result::Err(e) => {
      println("sync refused: errno {}", e.code())
      ret 2
    }
  }
  match sync_file_data(&p) {
    Result::Ok(_) => {}
    Result::Err(e) => {
      println("data sync refused: errno {}", e.code())
      ret 3
    }
  }
  match read_file_bytes(&p) {
    Result::Ok(bytes) => {
      if bytes.len() != 3usize || bytes[2] != 3u8 {
        ret 4
      }
      ret 0
    }
    Result::Err(e) => {
      println("read refused: errno {}", e.code())
      ret 5
    }
  }
}
