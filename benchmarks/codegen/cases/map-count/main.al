use std::collections::prelude::HashMap

fn main() -> i32 {
  mut m := HashMap::<usize, usize>::new()
  mut i := 0usize
  while i < 2000 {
    k := i % 64usize
    mut next := 1usize
    if Option::Some(count) := m.get(&k) {
      next = *count + 1usize
    }
    _ := m.insert(k, next)
    i = i + 1
  }
  println("{}", m.len())
  ret 0
}
