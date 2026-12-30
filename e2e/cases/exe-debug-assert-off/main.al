fn mark() -> bool {
  print("mark ran\n")
  ret false
}

fn main() -> i32 {
  debug_assert(mark(), "never\n")
  ret 0
}
