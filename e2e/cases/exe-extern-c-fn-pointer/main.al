// An extern "C" fn definition is a C-callable function whose body the
// compiler checks, and `extern "C" fn(A) -> R` is the pointer to one.
// Values of the pointer type may flow through locals, parameters,
// returns, and struct fields; calling through one needs the opt-in.
fn apply(f: extern "C" fn (i32) -> i32, x: i32) -> i32 {
  ret unsafe { f(x) }
}

extern "C" fn double(x: i32) -> i32 {
  ret x * 2i32
}

extern "C" fn add<T>(ctx: *u8) -> *u8 {
  // A generic extern "C" fn instantiated per turbofished reference.
  mut p := ctx as *mut i64

  unsafe { *p = *p + 1i64 }

  ret ctx
}

struct Holder {
  run: extern "C" fn (i32) -> i32,
}

fn main() -> i32 {
  if apply(double, 21i32) != 42i32 {
    ret 1
  }
  h := Holder { run: double }
  if apply(h.run, 100i32) != 200i32 {
    ret 2
  }
  mut storage := 41i64
  p := (&mut storage) as *mut u8
  f := add::<i64>;
  r := unsafe { f(p) }
  if r != p as *u8 {
    ret 3
  }
  if storage != 42i64 {
    ret 4
  }
  ret 0
}
