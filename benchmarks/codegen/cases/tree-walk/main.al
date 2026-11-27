struct Node {
  left: Option<Box<Node>>,
  right: Option<Box<Node>>,
}

fn build(d: i64) -> Node {
  if d > 0 {
    ret Node {
      left: Option::Some(Box::<Node>::new(build(d - 1))),
      right: Option::Some(Box::<Node>::new(build(d - 1))),
    }
  }
  ret Node { left: Option::None, right: Option::None }
}

fn count(n: &Node) -> i64 {
  mut c := 1i64
  match &n.left {
    Option::Some(k) => {
      c = c + count(k.get())
    }
    Option::None => {}
  }
  match &n.right {
    Option::Some(k) => {
      c = c + count(k.get())
    }
    Option::None => {}
  }
  ret c
}

fn main() -> i32 {
  t := build(12i64)
  println("{}", count(&t))
  ret 0
}
