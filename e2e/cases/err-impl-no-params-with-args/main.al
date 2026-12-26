struct W<T> {
  v: T,
}

impl W<i32> {
  fn tag(self: &W<i32>) -> i32 {
    ret 7
  }
}
