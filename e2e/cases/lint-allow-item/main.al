#[allow("missing-docs", reason = "the undocumented declaration is what the case exercises")]
pub fn api() -> i32 {
  ret 1
}

fn main() -> i32 {
  ret api()
}
