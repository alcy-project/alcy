// A block-scoped use the block never reads is unused-import's finding,
// the way a module-level one is, and the fix removes the statement.
fn probe() -> i32 {
  use std::sort::unstable::sort as srt
  ret 0
}

fn main() -> i32 {
  ret probe()
}
