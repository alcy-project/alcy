#[allow("unused-import", reason = "used only inside #[when(testing)]")]
use pair::util::answer

fn main() -> i32 {
  ret 0
}

#[when(testing)] {
  #[test]
  fn app_uses_sibling() {
    if answer() != 42 {
      panic("sibling answer drifted")
    }
  }
}
