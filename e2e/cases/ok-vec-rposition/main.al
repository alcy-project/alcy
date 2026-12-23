// `rposition` walks from the end.
fn main() -> i32 {
  mut v := Vec::<i32>::new()
  v.push(10)
  v.push(20)
  v.push(10)
  if v.rposition((_x: &i32) -> *_x == 10).or_panic("expected a value") != 2 {
    ret 1
  }
  if v.rposition((_x: &i32) -> *_x == 99).is_some() {
    ret 2
  }
  if v.rposition((_x: &i32) -> *_x > 5).or_panic("expected a value") != 2 {
    ret 3
  }
  mut e := Vec::<i32>::new()
  if e.rposition((_x: &i32) -> true).is_some() {
    ret 4
  }
  ret 0
}
