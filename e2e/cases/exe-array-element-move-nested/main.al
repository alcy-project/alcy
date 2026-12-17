// Element paths compose through nested arrays and aggregates, including
// arrays held by a temporary.
struct Res {
  n: i32,
}

impl Res {
  fn drop(self: Res) {
    println("drop {}", self.n)
  }
}

struct Box {
  r: Res,
  k: i32,
}

struct Holder {
  arr: [Res; 2],
}

fn make() -> Holder {
  ret Holder { arr: [Res { n: 1 }, Res { n: 2 }] }
}

fn nested_array() {
  arr := [[Res { n: 1 }, Res { n: 2 }], [Res { n: 3 }, Res { n: 4 }]]
  a := arr[0][1]
  _ := a
}

fn nested_field() {
  arr := [Box { r: Res { n: 1 }, k: 8 }, Box { r: Res { n: 2 }, k: 9 }]
  a := arr[0].r
  _ := a
}

fn temporary_literal() {
  a := [Res { n: 1 }, Res { n: 2 }][0]
  _ := a
}

fn temporary_field() {
  a := make().arr[0]
  _ := a
}

fn whole_array() {
  arr := [Res { n: 1 }, Res { n: 2 }]
  b := arr
  _ := b
}

fn main() {
  println("nested-array")
  nested_array()
  println("nested-field")
  nested_field()
  println("temp-literal")
  temporary_literal()
  println("temp-field")
  temporary_field()
  println("whole")
  whole_array()
}
