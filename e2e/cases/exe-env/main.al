// Environment access: an existing variable arrives as bytes, a
// missing one arrives as None. PATH is present in any normal process.
use std::env::env

fn main() -> i32 {
  match env("PATH") {
    Option::Some(bytes) => {
      if bytes.len() == 0 {
        ret 1
      }
    }
    Option::None => {
      ret 2
    }
  }
  match env("ALCY_E2E_ENV_DEFINITELY_NOT_SET_xyz123") {
    Option::Some(_) => {
      ret 3
    }
    Option::None => {}
  }
  ret 0
}
