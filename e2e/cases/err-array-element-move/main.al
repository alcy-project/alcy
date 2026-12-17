// A runtime index names no constant element the drop walk can skip:
// a value with a destructor cannot leave through one.
fn take(i: usize) -> i32 {
  a := [String::new(), String::new()]
  w := a[i]
  ret w.len_bytes() as i32
}

fn main() -> i32 {
  ret take(0)
}
