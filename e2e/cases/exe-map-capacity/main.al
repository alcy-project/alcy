// `with_capacity(n)` reserves room for at least `n` entries at the
// seven-eighths load, and the growth the table does then never fires
// for `n` inserts. `Vec` and `String` report exactly the requested
// room.
// A distinct key per number, so the fill inserts never replace one
// another.
fn fill_key(n: i32) -> String {
  mut s := String::with_capacity(3 as usize)
  s.push_char(char_from_u8((48 + n / 10) as u8).or_panic("an ASCII digit"))
  s.push_char(char_from_u8((48 + n % 10) as u8).or_panic("an ASCII digit"))
  s.push_char('f')
  ret s
}

fn main() -> i32 {
  mut m := HashMap::<String, i32>::with_capacity(8 as usize)
  if m.capacity() < 8 as usize {
    ret 1
  }
  cap := m.capacity()
  _ := m.insert(String::from("a"), 1)
  _ := m.insert(String::from("b"), 2)
  _ := m.insert(String::from("c"), 3)
  _ := m.insert(String::from("d"), 4)
  _ := m.insert(String::from("e"), 5)
  _ := m.insert(String::from("f"), 6)
  _ := m.insert(String::from("g"), 7)
  _ := m.insert(String::from("h"), 8)
  if m.len() != 8 as usize {
    ret 2
  }
  if m.capacity() != cap {
    ret 3
  }

  // The room the reservation bought holds these too: eight entries
  // sit well below seven eighths of the rounded-up table.
  _ := m.insert(String::from("i"), 9)
  if m.capacity() != cap {
    ret 4
  }
  if m.len() != 9 as usize {
    ret 5
  }

  // Filling to the load factor is what grows: fourteen entries fill a
  // sixteen-slot table, and the fifteenth rehashes into thirty-two.
  mut n := 10
  while n < 15 {
    _ := m.insert(fill_key(n), n)
    n = n + 1
  }
  if m.capacity() != cap {
    ret 6
  }
  _ := m.insert(String::from("j"), 15)
  if m.capacity() == cap {
    ret 7
  }

  mut v := Vec::<i32>::with_capacity(7 as usize)
  if v.capacity() != 7 as usize {
    ret 10
  }
  mut i := 0
  while i < 7 {
    v.push(i)
    i = i + 1
  }
  if v.capacity() != 7 as usize {
    ret 11
  }

  mut s := String::with_capacity(5 as usize)
  if s.capacity() != 5 as usize {
    ret 12
  }
  mut j := 0
  while j < 5 {
    s.push_char('a')
    j = j + 1
  }
  if s.capacity() != 5 as usize {
    ret 13
  }
  ret 0
}
