// `read_file_str` reads a whole file; a missing path is an error.
fn main() -> i32 {
  match read_file_str(&Path::from_str("main.al")) {
    Result::Ok(text) => {
      if text.len_bytes() == 0 {
        ret 1
      }
      if !text.as_str().contains("read_file_str") {
        ret 2
      }
    }
    Result::Err(_) => {
      ret 3
    }
  }
  if read_file_str(&Path::from_str("/nonexistent/alcy-no-such-file")).is_ok() {
    ret 4
  }
  ret 0
}
