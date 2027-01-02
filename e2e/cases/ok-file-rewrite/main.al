// A write over an existing file truncates it: the bytes the second
// write leaves are the file's whole content, and a stage the run
// refuses names the errno the runtime kept.

fn main() -> i32 {
  p := Path::from_str("alcy_probe_rewrite.bin")
  first := [104u8, 101u8, 108u8, 108u8, 111u8]
  second := [104u8, 105u8]
  match write_file_bytes(&p, first.as_slice()) {
    Result::Ok(_) => {}
    Result::Err(e) => {
      println("first write refused: errno {}", e.code())
      ret 10
    }
  }
  match write_file_bytes(&p, second.as_slice()) {
    Result::Ok(_) => {}
    Result::Err(e) => {
      println("rewrite refused: errno {}", e.code())
      ret 20
    }
  }
  match read_file_bytes(&p) {
    Result::Ok(b) => {
      if b.len() != 2usize {
        ret 30
      }
      if b[0] != 104u8 || b[1] != 105u8 {
        ret 31
      }
      ret 0
    }
    Result::Err(e) => {
      println("read refused: errno {}", e.code())
      ret 40
    }
  }
}
