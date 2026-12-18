// Threads: two workers on a shared channel feed values to the
// parent; the parent joins them and checks the total.

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
fn run() -> i32 {
  (sender, receiver) := channel::<i32>()
  worker := sender.clone()
  first := spawn([worker] () -> worker.send(2)).or_panic("first spawn")
  second := spawn([sender] () -> sender.send(40)).or_panic("second spawn")
  first.join().or_panic("first join").or_panic("first send")
  second.join().or_panic("second join").or_panic("second send")
  mut total := receiver.recv().or_panic("first receive")
  total += receiver.recv().or_panic("second receive")
  if total != 42 {
    ret 1
  }
  if current() == current() {
    ret 0
  }
  ret 2
}

#[when(target.freestanding || (target.os != "linux" && target.os != "darwin"))]
fn run() -> i32 {
  // The thread package exists only where a C runtime and its threads
  // do; elsewhere there is nothing to exercise.
  ret 0
}

fn main() -> i32 {
  ret run()
}
