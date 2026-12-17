// Each nested array is walked with its own element stride.
struct Res {
  n: i32,
}

impl Res {
  fn drop(self: Res) {
    println("drop {}", self.n)
  }
}

fn main() {
  arr := [[Res { n: 1 }, Res { n: 2 }], [Res { n: 3 }, Res { n: 4 }]]
  _ := arr
}
