struct Point {
  x: i32,
  y: i32,
}

fn dist2(p: Point) -> i32 {
  ret p.x * p.x + p.y * p.y
}

fn main() -> i32 {
  pt := Point { x: 3, y: 4 }
  println("{}", dist2(pt))
  ret 0
}
