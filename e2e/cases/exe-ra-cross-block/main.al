// An arithmetic value is defined in one block and read in several
// successors, with calls on the paths between them. Its register must
// survive every path.
fn bump(x: i64) -> i64 {
  ret x + 1
}

fn main() -> i32 {
  mut i := 0i64
  mut total := 0i64
  while i < 10 {
    base := i * 3
    if i < 5 {
      total = total + bump(base)
    } else {
      total = total + base
    }
    i = i + 1
  }
  if total != 140i64 {
    ret 1
  }
  println("ok")
  ret 0
}
