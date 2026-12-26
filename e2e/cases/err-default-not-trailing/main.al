// A parameter without a default may not follow one with it: the tail
// is what an omitted argument fills from, so a hole in the middle
// would leave the filling undefined.

struct Pair<T = i32, U> {
  first: T,
  second: U,
}
