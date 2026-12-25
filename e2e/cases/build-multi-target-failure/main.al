pub fn main() -> i32 {
  ret 0
}

// The error is a property of the one configuration the gate names, so
// the other target still builds and the run reports both outcomes.
#[when(target.os == "windows")]
fn broken() -> i32 {
  ret "not an i32"
}
