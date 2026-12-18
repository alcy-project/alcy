// File io through the raw syscalls: write a file, read it back, and
// check the bytes came back the same.
use io::file::read_file_str
use io::file::write_file_str

fn main() -> i32 {
  path := Path::from_str("alcy-e2e-freestanding-file.txt")
  if write_file_str(&path, "file io works\n").is_err() {
    ret 1
  }
  match read_file_str(&path) {
    Result::Ok(text) => {
      if text.as_str() != "file io works\n" {
        ret 2
      }
    }
    Result::Err(_) => {
      ret 3
    }
  }
  ret 0
}
