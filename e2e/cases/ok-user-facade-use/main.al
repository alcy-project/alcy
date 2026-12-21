// The package's own facade is reachable through the package root: the
// use names the surface a dependent would see.
use package::help

fn main() -> i32 {
  ret help()
}
