// A default type parameter is carried by a struct or an enum, whose
// uses fill their trailing arguments from it. A function's parameters
// have no such fill yet, so the declaration is refused.
//
// A value parameter takes no default either: its argument is the count
// the type names, not a type a use can omit.

struct Holder<T = i32> {
  value: T,
}

fn lift<T = i32>(x: T) -> T {
  ret x
}
