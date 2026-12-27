// Fahrenheit in, Celsius out: the other direction of the same
// conversion, sharing the units package with c2f.

use temperature::units::f_to_c

fn main() -> i32 {
  mut scanner := Scanner::stdin()
  fahrenheit := scanner.next_or_panic::<i32>("a temperature in degrees F")
  println("{}", f_to_c(fahrenheit))
  ret 0
}
