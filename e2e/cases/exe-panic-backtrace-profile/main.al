#[inline(never)]
fn g() {
  panic("boom\n")
}

#[inline(never)]
fn f() {
  g()
}

fn main() {
  f()
}
