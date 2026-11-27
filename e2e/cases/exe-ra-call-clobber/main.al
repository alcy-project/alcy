// More values stay live across calls than there are callee-saved
// registers. Every value must survive the call on each turn.
fn bump(x: i64) -> i64 {
  ret x + 1
}

fn main() -> i32 {
  mut a := 0i64
  mut b := 0i64
  mut c := 0i64
  mut d := 0i64
  mut e := 0i64
  mut f := 0i64
  mut i := 0i64
  while i < 8 {
    a = a + bump(i)
    b = b + bump(i + 1)
    c = c + bump(i + 2)
    d = d + bump(i + 3)
    e = e + bump(i + 4)
    f = f + bump(i + 5)
    i = i + 1
  }
  if a != 36i64 || b != 44i64 || c != 52i64 || d != 60i64 || e != 68i64 || f != 76i64 {
    ret 1
  }
  println("ok")
  ret 0
}
