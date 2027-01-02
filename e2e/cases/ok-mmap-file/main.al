// A mapping reads and writes the file where the kernel put it: the
// bytes a map hands back are the bytes the file holds, the writes go
// to the file when the flush answers, and a range names the bytes it
// asked for.

fn read_back(p: &Path) -> i32 {
  match read_file_bytes(p) {
    Result::Ok(bytes) => {
      if bytes.len() != 5usize {
        ret 7
      }
      if bytes[0] != 71u8 {
        ret 8
      }
      ret 0
    }
    Result::Err(_) => ret 6,
  }
}

fn main() -> i32 {
  p := Path::from_str("alcy_mmap_e2e.bin")
  data := [71u8, 111u8, 111u8, 100u8, 33u8]
  if write_file_bytes(&p, data.as_slice()).is_err() {
    ret 1
  }
  // A whole-file map agrees with the read call.
  match Mmap::map(&p) {
    Result::Ok(m) => {
      if m.len() != 5usize {
        ret 2
      }
      if m.as_slice()[0] != 71u8 || m.as_slice()[4] != 33u8 {
        ret 3
      }
    }
    Result::Err(e) => {
      println("map refused: errno {}", e.code())
      ret 4
    }
  }
  // A range names the bytes it asked for: two bytes from offset one.
  match Mmap::map_range(&p, 1u64, 2u64) {
    Result::Ok(m) => {
      if m.len() != 2usize {
        ret 5
      }
      if m.as_slice()[0] != 111u8 {
        ret 6
      }
    }
    Result::Err(e) => {
      println("range map refused: errno {}", e.code())
      ret 7
    }
  }
  // An offset at or past the end maps nothing at all.
  match Mmap::map_range(&p, 5u64, 4u64) {
    Result::Ok(m) => {
      if m.len() != 0usize {
        ret 8
      }
    }
    Result::Err(e) => {
      println("empty map refused: errno {}", e.code())
      ret 9
    }
  }
  // A path that names no file refuses the mapping rather than mapping
  // one.
  missing := Path::from_str("alcy_mmap_e2e_missing.bin")
  match Mmap::map(&missing) {
    Result::Ok(_) => ret 12,
    Result::Err(_) => {}
  }
  match MmapMut::map(&missing) {
    Result::Ok(_) => ret 13,
    Result::Err(_) => {}
  }
  // A mapping written through the pages, then flushed, is the file.
  match MmapMut::map(&p) {
    Result::Ok(mut m) => {
      bytes := m.as_mut_slice()
      bytes[0] = 71u8
      if m.flush().is_err() {
        ret 10
      }
    }
    Result::Err(e) => {
      println("mutable map refused: errno {}", e.code())
      ret 11
    }
  }
  ret read_back(&p)
}
