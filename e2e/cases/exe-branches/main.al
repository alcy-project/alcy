enum Shape {
  Circle(i32),
  Rect,
}

fn area(s: Shape) -> i32 {
  r := match s {
    Shape::Circle(x) => x,
    Shape::Rect => 0,
  }
  ret r
}

fn pick(n: i32) -> Option<i32> {
  if n <= 0 {
    ret None
  }
  ret Some(n * 2)
}

#[
  allow(
    "unused-variable",
    reason = "lint reports the None variant as an unused binding in this match case",
  )
]
fn main() -> i32 {
  a := area(Shape::Circle(21))
  v := match pick(a) {
    Some(x) => x,
    None => 0,
  }
  if v == 42 {
    println("ok")
    ret 0
  }
  println("bad")
  ret 1
}
