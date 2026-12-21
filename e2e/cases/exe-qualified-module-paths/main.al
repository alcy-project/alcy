// A member a module prefix reaches: the enum variants, the associated
// function, the associated and plain consts, all through `helper::`.
fn main() -> i32 {
  mut picked := 0
  match helper::Color::Red {
    helper::Color::Red => {
      picked = 1
    }
    helper::Color::Green => {
      picked = 2
    }
  }
  wrapped := helper::Wrap::new(10)
  values: [i32; helper::Wrap::TWICE] := [wrapped.n, helper::LIMIT]
  mut extra := 0
  match helper::Box::Some(1) {
    helper::Box::Some(v) => {
      extra = v
    }
    helper::Box::None => {
      extra = 0
    }
  }
  ret picked + wrapped.n + values[0] + values[1] + (helper::Wrap::TWICE * 20i32) + extra
}
