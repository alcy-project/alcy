// The feature gate reads the build's declared features: the manifest
// carries none, the runner passes `--feature=avx2`, so the avx2 arm
// answers.
#[when(target.has("avx2"))]
fn width() -> i32 {
  ret 1
}

#[when(!target.has("avx2"))]
fn width() -> i32 {
  ret 0
}

fn main() -> i32 {
  ret width()
}
