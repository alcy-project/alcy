// Sync: two threads increment one counter behind a mutex; the parent
// joins them and checks the total. Both closures borrow the counter,
// so this also exercises captures-by-reference across a join.

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
fn bump(counter: &Mutex<i32>, n: i32) -> i32 {
  mut done := 0i32
  mut i := 0i32
  while i < n {
    mut guard := counter.lock()
    *guard.get_mut() += 1
    done += 1
    i += 1
  }
  ret done
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
fn run() -> i32 {
  counter := Mutex::<i32>::new(0i32)
  first := spawn([&counter] () -> bump(&counter, 50)).or_panic("first spawn")
  second := spawn([&counter] () -> bump(&counter, 50)).or_panic("second spawn")
  first_moved := first.join().or_panic("first join")
  second_moved := second.join().or_panic("second join")
  if first_moved != 50 || second_moved != 50 {
    ret 2
  }
  guard := counter.lock()
  if *guard.get() != 100 {
    ret 3
  }
  ret 0
}

#[when(target.freestanding || (target.os != "linux" && target.os != "darwin"))]
fn run() -> i32 {
  // The sync package exists only where a C runtime and its threads
  // do; elsewhere there is nothing to exercise.
  ret 0
}

fn main() -> i32 {
  ret run()
}
