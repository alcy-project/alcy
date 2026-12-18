// Aggregates do not cross the C boundary: the ABI slice is scalars
// and pointers.
extern "C" fn pair_sum(s: (i32, i32)) -> i32 {
  ret s.0 + s.1
}

fn main() -> i32 {
  ret pair_sum((1i32, 2i32))
}
