// Moving a constant element leaves a hole that the array's end walk
// skips. Reinitialization fills it, and a conditional move uses a flag.
struct Res {
  n: i32,
}

impl Res {
  fn drop(self: Res) {
    println("drop {}", self.n)
  }
}

fn basic() {
  arr := [Res { n: 1 }, Res { n: 2 }]
  a := arr[0]
  _ := a
}

fn reassign() {
  mut arr := [Res { n: 1 }, Res { n: 2 }]
  a := arr[0]
  arr[0] = Res { n: 3 }
  _ := a
}

fn conditional(c: bool) {
  mut arr := [Res { n: 1 }, Res { n: 2 }]
  if c {
    a := arr[0]
    _ := a
  }
}

fn main() {
  println("basic")
  basic()
  println("reassign")
  reassign()
  println("conditional")
  conditional(true)
  conditional(false)
}
