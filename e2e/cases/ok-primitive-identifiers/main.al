pub fn u8() {}

pub fn main() {
  u8()
  str := "text"
  bool := true
  comp := 1usize
  spec := 2usize
  intrinsic := 3usize
  total := str.len_bytes() + comp + spec + intrinsic
  if bool {
    println("{}\n", total)
  }
}
