// The conversions every tool in the project shares. One package owns the
// arithmetic so the two commands cannot disagree about it.

pub fn c_to_f(celsius: i32) -> i32 {
  ret celsius * 9 / 5 + 32
}

pub fn f_to_c(fahrenheit: i32) -> i32 {
  ret (fahrenheit - 32) * 5 / 9
}
