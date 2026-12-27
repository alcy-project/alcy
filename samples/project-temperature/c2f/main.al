// Celsius in, Fahrenheit out: one number on standard input, one on
// standard output. The arithmetic is the units package's.

use temperature::units::c_to_f

fn main() -> i32 {
  mut scanner := Scanner::stdin()
  celsius := scanner.next_or_panic::<i32>("a temperature in degrees C")
  println("{}", c_to_f(celsius))
  ret 0
}
