// Values are loaded into scratch registers and forwarded through more
// copies before a call or a division. The copy chain must preserve each
// value on every turn of the loop.
fn bump(x: i64) -> i64 {
  ret x + 1
}

fn main() -> i32 {
  mut a := 0i64
  mut b := 0i64
  mut c := 0i64
  mut i := 0i64
  while i < 12 {
    a = a + bump(i)
    b = b + i * 7
    c = c + (b / 3)
    i = i + 1
  }
  if a != 78i64 || b != 462i64 || c != 666i64 {
    ret 1
  }
  println("ok")
  ret 0
}
