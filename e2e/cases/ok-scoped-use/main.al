// A use may be a statement in any block: the names it imports bind
// from the statement to the end of the enclosing block, an inner
// block's import shadows an outer one's, and the rules are the
// module's read against the block (modules.md).
fn main() -> i32 {
  use std::sort::unstable::sort as srt
  values := [3i32, 1i32, 2i32]
  srt(&mut values)
  if values[0] != 1i32 {
    ret 1
  }
  {
    // An inner import shadows the outer one's for its block.
    use std::sort::stable::sort as srt
    srt(&mut values)
  }
  srt(&mut values)
  if values[2] != 3i32 {
    ret 2
  }
  ret 0
}
