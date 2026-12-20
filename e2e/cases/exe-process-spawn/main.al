// Processes: spawn a child, collect its exit code and both output
// streams, and confirm the environment overlay reaches it.

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
fn bytes_eq(a: &[u8], b: str) -> bool {
  if a.len() != b.len_bytes() {
    ret false
  }
  mut i := 0usize
  while i < a.len() {
    if a[i] != b.byte(i) {
      ret false
    }
    i += 1
  }
  ret true
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
fn run() -> i32 {
  // A child that exits 3 reports exit status 3.
  match Command::new("/bin/sh").arg("-c").arg("exit 3").spawn() {
    Result::Ok(child) => {
      match child.wait() {
        Result::Ok(status) => {
          match status.code() {
            Option::Some(code) => {
              if code != 3 {
                ret 11
              }
            }
            Option::None => {
              ret 12
            }
          }
        }
        Result::Err(_) => {
          ret 13
        }
      }
    }
    Result::Err(_) => {
      ret 14
    }
  }

  // The output helper captures both streams and the status.
  match Command::new("/bin/sh").arg("-c").arg("printf alpha; printf beta 1>&2; exit 7").output() {
    Result::Ok(out) => {
      if !bytes_eq(out.stdout.as_slice(), "alpha") {
        ret 21
      }
      if !bytes_eq(out.stderr.as_slice(), "beta") {
        ret 22
      }
      match out.status.code() {
        Option::Some(code) => {
          if code != 7 {
            ret 23
          }
        }
        Option::None => {
          ret 24
        }
      }
    }
    Result::Err(_) => {
      ret 25
    }
  }

  // An environment overlay rides on top of a cleared environment.
  overlay :=
    Command::new("/bin/sh")
    .arg("-c")
    .arg("printf %s \"$ALCY_E2E_MARKER\"")
    .env("ALCY_E2E_MARKER", "process-e2e-ok")
    .env_clear()
  match overlay.output() {
    Result::Ok(out) => {
      if !bytes_eq(out.stdout.as_slice(), "process-e2e-ok") {
        ret 31
      }
    }
    Result::Err(_) => {
      ret 32
    }
  }

  ret 0
}

#[when(target.freestanding || (target.os != "linux" && target.os != "darwin"))]
fn run() -> i32 {
  // The process package exists only where a C runtime and its
  // posix_spawn do; elsewhere there is nothing to exercise.
  ret 0
}

fn main() -> i32 {
  ret run()
}
