// The platform errno maps to a stable portable kind. An unmapped
// number is Other, not a raw kind that happens to look valid. EAGAIN
// is deliberately omitted: its number differs between Linux and BSD.
use sys::error::ErrorKind
use sys::error::from_errno

fn kind_of(code: u32) -> ErrorKind {
  ret from_errno(code).or_panic("a nonzero errno reports an error").kind()
}

fn name(kind: ErrorKind) -> i32 {
  ret match kind {
    ErrorKind::Interrupted => {
      ret 1
    }
    ErrorKind::WouldBlock => {
      ret 2
    }
    ErrorKind::NotFound => {
      ret 3
    }
    ErrorKind::PermissionDenied => {
      ret 4
    }
    ErrorKind::BrokenPipe => {
      ret 5
    }
    ErrorKind::InvalidInput => {
      ret 6
    }
    ErrorKind::Other => {
      ret 0
    }
  }
}

fn main() -> i32 {
  if name(kind_of(4)) != 1 {
    ret 1
  }
  if name(kind_of(2)) != 3 {
    ret 2
  }
  if name(kind_of(13)) != 4 {
    ret 3
  }
  if name(kind_of(32)) != 5 {
    ret 4
  }
  if name(kind_of(22)) != 6 {
    ret 5
  }
  if name(kind_of(9999999)) != 0 {
    ret 6
  }
  ret 0
}
