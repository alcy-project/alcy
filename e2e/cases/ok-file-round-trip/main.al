// A compiler reads a source file and writes its output back out.
fn main() -> i32 {
  path := Path::from_str("alcy-probe-io.txt")
  if write_file_str(&path, "hello\nworld").is_err() {
    ret 1
  }
  match read_file_str(&path) {
    Result::Ok(back) => {
      if back.as_str() != "hello\nworld" {
        ret 2
      }
      if back.len_bytes() != 11 {
        ret 3
      }
      if back.byte(5) != 0x0au8 {
        ret 4
      }
    }
    Result::Err(_) => {
      ret 5
    }
  }
  ret 0
}
