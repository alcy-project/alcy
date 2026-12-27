// A block import binds from its statement onward: a name read before
// the use that brings it resolves through the enclosing scopes only,
// and the report is the unresolved name at the read.
fn main() -> i32 {
  values := [3i32, 1i32]
  srt(&mut values)
  use std::sort::unstable::sort as srt
  ret 0
}
