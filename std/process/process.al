// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// `alcy/std/process`: spawning and waiting on child processes.
//
// The child is spawned with posix_spawn(3), not fork(2), so the
// parent keeps its locks, its allocator and its signal state across
// the spawn, and the child runs the C library's exec path directly.
// The module exists only on the Unix targets the C runtime serves,
// and not under the kernel-only link, which has no libc to call.
//
// Environment overlay reads the parent's environment: through
// /proc/self/environ on Linux (the environment the process started
// with, which is what the kernel hands a spawned child anyway), and
// through _NSGetEnviron on macOS (the live table, current values).
// _NSGetEnviron returns the address of the environ global, so the
// table itself is one dereference away.

// The actions list is 4 KiB: far beyond what either libc writes.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
extern "C" {
  fn posix_spawn(
    pid: *mut i32,
    path: *u8,
    actions: *mut u64,
    attr: *u8,
    argv: *mut *u8,
    envp: *mut *u8,
  ) ->
    i32

  fn posix_spawnp(
    pid: *mut i32,
    file: *u8,
    actions: *mut u64,
    attr: *u8,
    argv: *mut *u8,
    envp: *mut *u8,
  ) ->
    i32
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
extern "C" {
  fn posix_spawn_file_actions_init(actions: *mut u64) -> i32

  fn posix_spawn_file_actions_destroy(actions: *mut u64) -> i32

  fn posix_spawn_file_actions_adddup2(actions: *mut u64, fd: i32, newfd: i32) -> i32

  fn posix_spawn_file_actions_addopen(actions: *mut u64, fd: i32, path: *u8, oflag: i32, mode: i32) ->
    i32

  fn posix_spawn_file_actions_addchdir_np(actions: *mut u64, path: *u8) -> i32

  fn close(fd: i32) -> i32

  fn pipe(fds: *mut i32) -> i32

  fn fcntl(fd: i32, cmd: i32, arg: i32) -> i32

  fn waitpid(pid: i32, status: *mut i32, options: i32) -> i32

  fn kill(pid: i32, sig: i32) -> i32
}

// Linux reads the parent's environment from /proc/self/environ.
#[when(!target.freestanding && target.os == "linux")]
extern "C" {
  fn open(path: *u8, oflag: i32) -> i32
}

#[when(!target.freestanding && target.os == "darwin")]
extern "C" {
  // `char ***_NSGetEnviron(void)`: a pointer to the `environ` global,
  // not the table itself.
  fn _NSGetEnviron() -> *mut *mut *u8
}

// EINTR on both Linux and macOS; a signal landing in waitpid or read
// is not a failure of the call.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
const EINTR: i32 := 4

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
const EINVAL: i32 := 22

// SIGKILL, for Child::kill. Both platforms use 9.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
const SIGKILL: i32 := 9

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
const O_RDONLY: i32 := 0

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
const O_WRONLY: i32 := 1

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
const F_SETFD: i32 := 2

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
const FD_CLOEXEC: i32 := 1

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use std::alloc::vec::Vec

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use std::ffi::cstring::CString

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use std::sys::error::ErrorKind

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use std::sys::error::OsError

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use std::sys::error::errno

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use std::sys::error::from_errno

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use std::sys::raw::read

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use std::sys::fd::Fd

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use std::text::string::String

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use std::thread::prelude::JoinHandle

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
use std::thread::prelude::spawn

// What the child process does with the three standard descriptors.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub enum Stdio {
  // Share the parent's descriptor, unmodified.
  Inherit,
  // /dev/null: input reads as end of file, output is discarded.
  Null,
  // A pipe to or from the parent, for programs whose output is data.
  Piped,
}

// How the child ended: the exit code the kernel reports, or the
// signal that stopped it.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub struct ExitStatus {
  raw: i32,
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
impl ExitStatus {
  // The exit code when the child exited normally, or `None` when a
  // signal stopped it.
  pub fn code(self: &Self) -> Option<i32> {
    if (self.raw & 0x7f) == 0 {
      ret Option::Some((self.raw >> 8) & 0xff)
    }
    ret Option::None
  }

  // The signal number when a signal stopped the child, or `None`
  // when it exited on its own.
  pub fn signal(self: &Self) -> Option<i32> {
    sig := self.raw & 0x7f
    if sig != 0 && sig != 0x7f {
      ret Option::Some(sig)
    }
    ret Option::None
  }

  // Whether the child exited with status zero.
  pub fn success(self: &Self) -> bool {
    match self.code() {
      Option::Some(c) => ret c == 0,
      Option::None => ret false,
    }
  }
}

// What the child produced, gathered after the fact: the status it
// exited with and everything it wrote to the two output pipes.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub struct Output {
  pub status: ExitStatus,
  pub stdout: Vec<u8>,
  pub stderr: Vec<u8>,
}

// A handle to a running child. Waiting consumes it; dropping it
// closes any pipes the parent holds, but a child that outlives its
// handle is reparented, not reaped, so zombies happen if you let the
// handle go without waiting.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub struct Child {
  pid: i32,
  stdin: Option<i32>,
  stdout: Option<i32>,
  stderr: Option<i32>,
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
fn wait_pid(pid: i32) -> Result<ExitStatus, OsError> {
  loop {
    mut status := 0i32
    rc := unsafe { waitpid(pid, &mut status as *mut i32, 0) }
    if rc == -1 {
      e := errno()
      if e == EINTR {
        continue
      }
      ret Result::Err(from_errno(e as u32).or_panic("a reported errno is an errno"))
    }
    ret Result::Ok(ExitStatus { raw: status })
  }
}

// SIGKILL the child, then reap it whatever happens. Used when a
// half-finished setup has a child running that the caller can no
// longer reach through a handle.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
fn kill_and_reap(pid: i32) {
  _ := unsafe { kill(pid, SIGKILL) }
  mut done := false
  while !done {
    mut status := 0i32
    rc := unsafe { waitpid(pid, &mut status as *mut i32, 0) }
    if rc != -1 {
      done = true
    } else if errno() != EINTR {
      done = true
    }
  }
}

// Reads a descriptor to end of file. Interrupted reads are retried;
// the descriptor is left open for the caller to close.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
fn read_all(fd: i32) -> Result<Vec<u8>, OsError> {
  fd_view := unsafe { Fd::from_raw(fd) }
  mut out := Vec::<u8>::with_capacity(256)
  mut buf := [0u8; 4096]
  mut done := false
  while !done {
    match read(fd_view, &mut buf[..]) {
      Result::Ok(n) => {
        if n == 0 {
          done = true
        } else {
          mut i := 0usize
          while i < n {
            out.push(buf[i])
            i += 1
          }
        }
      }
      Result::Err(e) => {
        match e.kind() {
          ErrorKind::Interrupted => {}
          _ => ret Result::Err(e),
        }
      }
    }
  }
  ret Result::Ok(out)
}

// Everything a child wrote to one of its pipes, as bytes. Closes the
// descriptor when the child ends the stream.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
fn drain_fd(fd: i32) -> Result<Vec<u8>, OsError> {
  result := read_all(fd)
  _ := unsafe { close(fd) }
  ret result
}

// Waits for a reader thread and unwraps the one result inside the
// other.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
fn join_reader(handle: JoinHandle<Result<Vec<u8>, OsError>>) -> Result<Vec<u8>, OsError> {
  match handle.join() {
    Result::Ok(inner) => ret inner,
    Result::Err(e) => ret Result::Err(e),
  }
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
impl Child {
  // The child's process identifier.
  pub fn id(self: &Self) -> i32 {
    ret self.pid
  }

  // Waits for the child to exit and reports how it did. Calling wait
  // twice on the same child is not possible: the first call consumes
  // the handle.
  pub fn wait(self: Self) -> Result<ExitStatus, OsError> {
    ret wait_pid(self.pid)
  }

  // Asks the child to die by SIGKILL. Reaping is still the
  // caller's job: `kill` says nothing about whether the signal was
  // delivered, only what the kernel said about asking for it.
  pub fn kill(self: &Self) -> Result<(), OsError> {
    rc := unsafe { kill(self.pid, SIGKILL) }
    if rc == -1 {
      ret Result::Err(from_errno(errno() as u32).or_panic("a reported errno is an errno"))
    }
    ret Result::Ok(())
  }

  // Closes the pipe ends the parent kept. The child keeps its own.
  fn drop(self: Self) {
    match &self.stdin {
      Option::Some(fd) => {
        _ := unsafe { close(*fd) }
      }
      Option::None => {}
    }
    match &self.stdout {
      Option::Some(fd) => {
        _ := unsafe { close(*fd) }
      }
      Option::None => {}
    }
    match &self.stderr {
      Option::Some(fd) => {
        _ := unsafe { close(*fd) }
      }
      Option::None => {}
    }
  }
}

// The parameters of a child process before it exists. Everything the
// parent decides about the child lives here; nothing about the child
// exists until `spawn` or `output` is called.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
pub struct Command {
  program: String,
  args: Vec<String>,
  overlays: Vec<(String, String)>,
  clear_env: bool,
  cwd: Option<String>,
  stdin: Stdio,
  stdout: Stdio,
  stderr: Stdio,
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
fn einval() -> OsError {
  ret from_errno(EINVAL as u32).or_panic("EINVAL is an errno")
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
fn close_fds(fds: Vec<i32>) {
  for fd in fds.into_iter() {
    _ := unsafe { close(fd) }
  }
}

// Opens both ends of a pipe and marks them close-on-exec, so the
// parent's other children never inherit them.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
fn make_pipe() -> Result<(i32, i32), OsError> {
  mut fds := [0i32; 2]
  rc := unsafe { pipe(&mut fds[0] as *mut i32) }
  if rc == -1 {
    ret Result::Err(from_errno(errno() as u32).or_panic("a reported errno is an errno"))
  }
  rc0 := unsafe { fcntl(fds[0], F_SETFD, FD_CLOEXEC) }
  rc1 := unsafe { fcntl(fds[1], F_SETFD, FD_CLOEXEC) }
  if rc0 == -1 || rc1 == -1 {
    e := errno()
    _ := unsafe { close(fds[0]) }
    _ := unsafe { close(fds[1]) }
    ret Result::Err(from_errno(e as u32).or_panic("a reported errno is an errno"))
  }
  ret Result::Ok((fds[0], fds[1]))
}

// The index of the first occurrence of `byte` in `bytes`.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
fn find_byte(bytes: &[u8], byte: u8) -> Option<usize> {
  mut i := 0usize
  while i < bytes.len() {
    if bytes[i] == byte {
      ret Option::Some(i)
    }
    i += 1
  }
  ret Option::None
}

// Splits one environment entry into its key and value, and shares a
// copy of the pair. Entries with no byte before the `=`, or whose
// halves are not UTF-8, are dropped: the child can only carry what it
// can name.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
fn push_env_entry(out: &mut Vec<(String, String)>, entry: &[u8]) {
  match find_byte(entry, 61u8) {
    Option::Some(eq) => {
      if eq != 0 {
        match String::try_from_slice(unsafe { slice_from_parts(slice_at(entry, 0), eq) }) {
          Result::Ok(key) => {
            match String::try_from_slice(
              unsafe { slice_from_parts(slice_at(entry, eq + 1), entry.len() - eq - 1) }
            ) {
              Result::Ok(value) => out.push((key, value)),
              Result::Err(_) => {}
            }
          }
          Result::Err(_) => {}
        }
      }
    }
    Option::None => {}
  }
}

// Splits a NUL-separated blob of `KEY=VALUE` entries.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
fn split_environ(blob: &[u8]) -> Vec<(String, String)> {
  mut out := Vec::<(String, String)>::new()
  mut start := 0usize
  while start < blob.len() {
    mut end := start
    while end < blob.len() && blob[end] != 0u8 {
      end += 1
    }
    push_env_entry(&mut out, unsafe { slice_from_parts(slice_at(blob, start), end - start) })
    start = end + 1
  }
  ret out
}

// Reads the parent's environment as KEY=VALUE pairs. Linux reads
// /proc/self/environ, macOS asks the C library. Both spell the child
// environment the spawn call replaces; the values are verbatim.
#[when(!target.freestanding && target.os == "linux")]
fn read_parent_environ() -> Vec<(String, String)> {
  path := CString::from_str("/proc/self/environ").or_panic("a constant with no NUL bytes is valid")
  fd := unsafe { open(path.as_ptr(), O_RDONLY) }
  if fd < 0 {
    ret Vec::<(String, String)>::new()
  }
  mut blob := Vec::<u8>::new()
  match read_all(fd) {
    Result::Ok(bytes) => {
      blob = bytes
    }
    Result::Err(_) => {}
  }
  _ := unsafe { close(fd) }
  ret split_environ(blob.as_slice())
}

#[when(!target.freestanding && target.os == "darwin")]
fn read_parent_environ() -> Vec<(String, String)> {
  mut blob := Vec::<u8>::new()
  base := unsafe { *_NSGetEnviron() }
  if base == (0 as *mut *u8) {
    ret Vec::<(String, String)>::new()
  }
  mut i := 0isize
  mut done := false
  while !done {
    entry := unsafe { *ptr_offset(base, i) }
    if entry == (0 as *u8) {
      done = true
    } else {
      mut j := 0isize
      mut inner_done := false
      while !inner_done {
        b := unsafe { *ptr_offset(entry, j) }
        if b == 0u8 {
          inner_done = true
        } else {
          blob.push(b)
          j += 1
        }
      }
      blob.push(0u8)
      i += 1
    }
  }
  ret split_environ(blob.as_slice())
}

// Merges the overlays on top of the inherited environment. An
// overlay key replaces the inherited value; `clear` drops the
// inherited half entirely before this runs.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
fn merged_environment(base: Vec<(String, String)>, overlays: Vec<(String, String)>) -> Vec<(
  String,
  String,
)> {
  mut merged := base
  for item in overlays.into_iter() {
    (key, value) := item
    mut replaced := false
    mut at := 0usize
    mut i := 0usize
    while i < merged.len() {
      if merged[i].0.as_str() == key.as_str() {
        replaced = true
        at = i
        break
      }
      i += 1
    }
    if replaced {
      merged[at] = (key, value)
    } else {
      merged.push((key, value))
    }
  }
  ret merged
}

// Renders entries as NUL-terminated KEY=VALUE strings and collects
// the pointers the C library wants, keeping the owning strings next
// to them. Entries whose value cannot be terminated are dropped.
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
fn env_pointer_array(entries: &Vec<(String, String)>) -> (Vec<CString>, Vec<*u8>) {
  mut owners := Vec::<CString>::new()
  for entry in entries.iter() {
    mut joined := String::from(entry.0.as_str())
    joined.push_str("=")
    joined.push_str(entry.1.as_str())
    match CString::from_str(joined.as_str()) {
      Result::Ok(cstr) => owners.push(cstr),
      // An entry with a NUL byte cannot cross the exec boundary;
      // drop it rather than fail the spawn. This is unreachable for
      // keys and values built from safe alcy strings without NULs,
      // which `env()` cannot produce.
      Result::Err(_) => {}
    }
  }
  mut pointers := Vec::<*u8>::with_capacity(owners.len() + 1)
  for item in owners.iter() {
    pointers.push(item.as_ptr())
  }
  pointers.push(0 as *u8)
  ret (owners, pointers)
}

// The spawn itself, sharing the pieces `Command::spawn` and
// `Command::output` need. Returns the child's pid and the parent's
// ends of the three pipes (stdin/stdout/stderr of the child).
#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
fn spawn_parts(command: Command) -> Result<(i32, Option<i32>, Option<i32>, Option<i32>), OsError> {
  prog := match CString::from_str(command.program.as_str()) {
    Result::Ok(p) => p,
    Result::Err(_) => ret Result::Err(einval()),
  }
  mut argv_owner := Vec::<CString>::new()
  argv_owner.push(prog)
  for arg in command.args.into_iter() {
    match CString::from_str(arg.as_str()) {
      Result::Ok(cstr) => argv_owner.push(cstr),
      Result::Err(_) => ret Result::Err(einval()),
    }
  }
  mut argv := Vec::<*u8>::with_capacity(argv_owner.len() + 1)
  for item in argv_owner.iter() {
    argv.push(item.as_ptr())
  }
  argv.push(0 as *u8)
  mut argv_slice := argv.as_mut_slice()
  argv_ptr := unsafe { slice_at_mut(argv_slice, 0) } as *mut *u8
  prog_ptr := argv_owner.at(0).or_panic("argv always holds the program").as_ptr()
  has_slash := command.program.as_str().contains("/")

  mut base := Vec::<(String, String)>::new()
  if !command.clear_env {
    base = read_parent_environ()
  }
  env_pairs := merged_environment(base, command.overlays)
  (env_owner, envp0) := env_pointer_array(&env_pairs)
  mut envp := envp0
  mut envp_ptr := 0 as *mut *u8
  if env_pairs.len() > 0 || command.clear_env {
    mut envp_slice := envp.as_mut_slice()
    envp_ptr = unsafe { slice_at_mut(envp_slice, 0) } as *mut *u8
  }

  mut actions := [0u64; 512]
  init := unsafe { posix_spawn_file_actions_init(&mut actions[0] as *mut u64) }
  if init != 0 {
    ret Result::Err(from_errno(init as u32).or_panic("a reported spawn error is an errno"))
  }

  // Every pipe descriptor this function opens is in parent_fds; on
  // failure every one of them is returned to the kernel. The ends
  // the child keeps are also listed in child_fds, which the success
  // path closes once the spawn took place.
  mut parent_fds := Vec::<i32>::new()
  mut child_fds := Vec::<i32>::new()

  mut stdin_fd: Option<i32> := Option::None
  match command.stdin {
    Stdio::Piped => {
      match make_pipe() {
        Result::Ok(pair) => {
          (read_end, write_end) := pair
          parent_fds.push(read_end)
          parent_fds.push(write_end)
          child_fds.push(read_end)
          dup := unsafe {
            posix_spawn_file_actions_adddup2(&mut actions[0] as *mut u64, read_end, 0)
          }
          if dup != 0 {
            close_fds(parent_fds)
            _ := unsafe { posix_spawn_file_actions_destroy(&mut actions[0] as *mut u64) }
            ret Result::Err(from_errno(dup as u32).or_panic("a reported spawn error is an errno"))
          }
          stdin_fd = Option::Some(write_end)
        }
        Result::Err(e) => {
          _ := unsafe { posix_spawn_file_actions_destroy(&mut actions[0] as *mut u64) }
          ret Result::Err(e)
        }
      }
    }
    Stdio::Null => {
      devnull := CString::from_str("/dev/null").or_panic("a constant with no NUL bytes is valid")
      n := unsafe {
        posix_spawn_file_actions_addopen(
          &mut actions[0] as *mut u64,
          0,
          devnull.as_ptr(),
          O_RDONLY,
          0,
        )
      }
      if n != 0 {
        _ := unsafe { posix_spawn_file_actions_destroy(&mut actions[0] as *mut u64) }
        ret Result::Err(from_errno(n as u32).or_panic("a reported spawn error is an errno"))
      }
    }
    Stdio::Inherit => {}
  }

  mut stdout_fd: Option<i32> := Option::None
  match command.stdout {
    Stdio::Piped => {
      match make_pipe() {
        Result::Ok(pair) => {
          (read_end, write_end) := pair
          parent_fds.push(read_end)
          parent_fds.push(write_end)
          child_fds.push(write_end)
          dup := unsafe {
            posix_spawn_file_actions_adddup2(&mut actions[0] as *mut u64, write_end, 1)
          }
          if dup != 0 {
            close_fds(parent_fds)
            _ := unsafe { posix_spawn_file_actions_destroy(&mut actions[0] as *mut u64) }
            ret Result::Err(from_errno(dup as u32).or_panic("a reported spawn error is an errno"))
          }
          stdout_fd = Option::Some(read_end)
        }
        Result::Err(e) => {
          close_fds(parent_fds)
          _ := unsafe { posix_spawn_file_actions_destroy(&mut actions[0] as *mut u64) }
          ret Result::Err(e)
        }
      }
    }
    Stdio::Null => {
      devnull := CString::from_str("/dev/null").or_panic("a constant with no NUL bytes is valid")
      n := unsafe {
        posix_spawn_file_actions_addopen(
          &mut actions[0] as *mut u64,
          1,
          devnull.as_ptr(),
          O_WRONLY,
          0o666,
        )
      }
      if n != 0 {
        close_fds(parent_fds)
        _ := unsafe { posix_spawn_file_actions_destroy(&mut actions[0] as *mut u64) }
        ret Result::Err(from_errno(n as u32).or_panic("a reported spawn error is an errno"))
      }
    }
    Stdio::Inherit => {}
  }

  mut stderr_fd: Option<i32> := Option::None
  match command.stderr {
    Stdio::Piped => {
      match make_pipe() {
        Result::Ok(pair) => {
          (read_end, write_end) := pair
          parent_fds.push(read_end)
          parent_fds.push(write_end)
          child_fds.push(write_end)
          dup := unsafe {
            posix_spawn_file_actions_adddup2(&mut actions[0] as *mut u64, write_end, 2)
          }
          if dup != 0 {
            close_fds(parent_fds)
            _ := unsafe { posix_spawn_file_actions_destroy(&mut actions[0] as *mut u64) }
            ret Result::Err(from_errno(dup as u32).or_panic("a reported spawn error is an errno"))
          }
          stderr_fd = Option::Some(read_end)
        }
        Result::Err(e) => {
          close_fds(parent_fds)
          _ := unsafe { posix_spawn_file_actions_destroy(&mut actions[0] as *mut u64) }
          ret Result::Err(e)
        }
      }
    }
    Stdio::Null => {
      devnull := CString::from_str("/dev/null").or_panic("a constant with no NUL bytes is valid")
      n := unsafe {
        posix_spawn_file_actions_addopen(
          &mut actions[0] as *mut u64,
          2,
          devnull.as_ptr(),
          O_WRONLY,
          0o666,
        )
      }
      if n != 0 {
        close_fds(parent_fds)
        _ := unsafe { posix_spawn_file_actions_destroy(&mut actions[0] as *mut u64) }
        ret Result::Err(from_errno(n as u32).or_panic("a reported spawn error is an errno"))
      }
    }
    Stdio::Inherit => {}
  }

  match command.cwd {
    Option::Some(dir) => {
      match CString::from_str(dir.as_str()) {
        Result::Ok(dir_cstr) => {
          n := unsafe {
            posix_spawn_file_actions_addchdir_np(&mut actions[0] as *mut u64, dir_cstr.as_ptr())
          }
          if n != 0 {
            close_fds(parent_fds)
            _ := unsafe { posix_spawn_file_actions_destroy(&mut actions[0] as *mut u64) }
            ret Result::Err(from_errno(n as u32).or_panic("a reported spawn error is an errno"))
          }
        }
        Result::Err(_) => {
          close_fds(parent_fds)
          _ := unsafe { posix_spawn_file_actions_destroy(&mut actions[0] as *mut u64) }
          ret Result::Err(einval())
        }
      }
    }
    Option::None => {}
  }

  mut rc := -1
  mut pid := 0i32
  if has_slash {
    rc = unsafe {
      posix_spawn(
        &mut pid as *mut i32,
        prog_ptr,
        &mut actions[0] as *mut u64,
        0 as *u8,
        argv_ptr,
        envp_ptr,
      )
    }
  } else {
    rc = unsafe {
      posix_spawnp(
        &mut pid as *mut i32,
        prog_ptr,
        &mut actions[0] as *mut u64,
        0 as *u8,
        argv_ptr,
        envp_ptr,
      )
    }
  }
  if rc != 0 {
    close_fds(parent_fds)
    _ := unsafe { posix_spawn_file_actions_destroy(&mut actions[0] as *mut u64) }
    ret Result::Err(from_errno(rc as u32).or_panic("a reported spawn error is an errno"))
  }
  close_fds(child_fds)
  _ := unsafe { posix_spawn_file_actions_destroy(&mut actions[0] as *mut u64) }
  ret Result::Ok((pid, stdin_fd, stdout_fd, stderr_fd))
}

#[when(!target.freestanding && (target.os == "linux" || target.os == "darwin"))]
impl Command {
  pub fn new(program: str) -> Command {
    ret Command {
      program: String::from(program),
      args: Vec::<String>::new(),
      overlays: Vec::<(String, String)>::new(),
      clear_env: false,
      cwd: Option::None,
      stdin: Stdio::Inherit,
      stdout: Stdio::Inherit,
      stderr: Stdio::Inherit,
    }
  }

  // Appends one argument. The program is never re-read as arguments:
  // the string given to `new` is the executable, verbatim.
  pub fn arg(mut self: Self, arg: str) -> Self {
    self.args.push(String::from(arg))
    ret self
  }

  // Appends several arguments, in order.
  pub fn args(mut self: Self, args: &[str]) -> Self {
    for a in args.iter() {
      self.args.push(String::from(*a))
    }
    ret self
  }

  // Sets or replaces one variable in the child's environment. Like
  // the parent environment is inherited unless `env_clear` was asked,
  // so the override rides on top of it.
  pub fn env(mut self: Self, key: str, value: str) -> Self {
    self.overlays.push((String::from(key), String::from(value)))
    ret self
  }

  // Clears the inherited environment: the child sees exactly the
  // variables set through `env`, nothing else.
  pub fn env_clear(mut self: Self) -> Self {
    self.clear_env = true
    ret self
  }

  // Sets the working directory of the child.
  pub fn cwd(mut self: Self, dir: str) -> Self {
    self.cwd = Option::Some(String::from(dir))
    ret self
  }

  pub fn stdin(mut self: Self, stdio: Stdio) -> Self {
    self.stdin = stdio
    ret self
  }

  pub fn stdout(mut self: Self, stdio: Stdio) -> Self {
    self.stdout = stdio
    ret self
  }

  pub fn stderr(mut self: Self, stdio: Stdio) -> Self {
    self.stderr = stdio
    ret self
  }

  // Spawns the program and returns a handle to it. When the name
  // holds a slash it is a path; otherwise it is looked up on PATH,
  // the same rule the shell uses.
  pub fn spawn(self: Self) -> Result<Child, OsError> {
    match spawn_parts(self) {
      Result::Ok(parts) => {
        (pid, stdin, stdout, stderr) := parts
        ret Result::Ok(Child { pid: pid, stdin: stdin, stdout: stdout, stderr: stderr })
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  // Spawns the program with its output piped back, waits for it to
  // exit, and reports everything it wrote. The child's stdin is left
  // as configured; both output streams are captured on reader
  // threads, so a child writing heavily to both cannot deadlock the
  // parent.
  pub fn output(mut self: Self) -> Result<Output, OsError> {
    self.stdout = Stdio::Piped
    self.stderr = Stdio::Piped
    match spawn_parts(self) {
      Result::Err(e) => ret Result::Err(e),
      Result::Ok(parts) => {
        (pid, stdin_fd, stdout_fd, stderr_fd) := parts
        match stdin_fd {
          Option::Some(fd) => {
            _ := unsafe { close(fd) }
          }
          Option::None => {}
        }
        out_fd := stdout_fd.or_panic("output() always pipes stdout")
        err_fd := stderr_fd.or_panic("output() always pipes stderr")
        out_join := match spawn([out_fd]() -> drain_fd(out_fd)) {
          Result::Ok(h) => h,
          Result::Err(e) => {
            _ := unsafe { close(out_fd) }
            _ := unsafe { close(err_fd) }
            kill_and_reap(pid)
            ret Result::Err(e)
          }
        }
        err_join := match spawn([err_fd]() -> drain_fd(err_fd)) {
          Result::Ok(h) => h,
          Result::Err(e) => {
            _ := unsafe { close(err_fd) }
            kill_and_reap(pid)
            _ := join_reader(out_join)
            ret Result::Err(e)
          }
        }
        status := match wait_pid(pid) {
          Result::Ok(s) => s,
          Result::Err(e) => {
            kill_and_reap(pid)
            _ := join_reader(out_join)
            _ := join_reader(err_join)
            ret Result::Err(e)
          }
        }
        stdout_bytes := match join_reader(out_join) {
          Result::Ok(b) => b,
          Result::Err(e) => {
            _ := join_reader(err_join)
            ret Result::Err(e)
          }
        }
        stderr_bytes := match join_reader(err_join) {
          Result::Ok(b) => b,
          Result::Err(e) => ret Result::Err(e),
        }
        ret Result::Ok(Output { status: status, stdout: stdout_bytes, stderr: stderr_bytes })
      }
    }
  }
}

#[when(testing && !target.freestanding && (target.os == "linux" || target.os == "darwin"))] {
  fn bytes_eq_str(bytes: &[u8], s: str) -> bool {
    if bytes.len() != s.len_bytes() {
      ret false
    }
    mut i := 0usize
    while i < bytes.len() {
      if bytes[i] != s.byte(i) {
        ret false
      }
      i += 1
    }
    ret true
  }

  fn assert(ok: bool, what: str) {
    if !ok {
      panic(what)
    }
  }

  #[test]
  fn exit_status_decodes_exit_code() {
    status := ExitStatus { raw: 3 << 8 }
    match status.code() {
      Option::Some(code) => assert(code == 3, "the exit code is the high byte"),
      Option::None => panic("an exited child has an exit code"),
    }
    match status.signal() {
      Option::Some(_) => panic("an exited child has no signal"),
      Option::None => {}
    }
    assert(!status.success(), "exit 3 is not success")
    zero := ExitStatus { raw: 0 }
    assert(zero.success(), "exit 0 is success")
  }

  #[test]
  fn exit_status_decodes_signal() {
    status := ExitStatus { raw: 9 }
    match status.signal() {
      Option::Some(sig) => assert(sig == 9, "the stopping signal is reported"),
      Option::None => panic("a signalled child has a signal"),
    }
    match status.code() {
      Option::Some(_) => panic("a signalled child has no exit code"),
      Option::None => {}
    }
    assert(!status.success(), "a signalled child is not success")
  }

  #[test]
  fn merged_environment_replaces_overlay() {
    mut base := Vec::<(String, String)>::new()
    base.push((String::from("A"), String::from("1")))
    base.push((String::from("B"), String::from("2")))
    mut overlays := Vec::<(String, String)>::new()
    overlays.push((String::from("B"), String::from("20")))
    overlays.push((String::from("C"), String::from("3")))
    merged := merged_environment(base, overlays)
    assert(merged.len() == 3, "one overlay replaces, one appends")
    assert(merged[0].0.as_str() == "A", "the first entry is kept")
    assert(merged[0].1.as_str() == "1", "the first value is kept")
    assert(merged[1].1.as_str() == "20", "the overlay replaced the value in place")
    assert(merged[2].0.as_str() == "C", "the new key is appended")
  }

  #[test]
  fn env_pointer_array_terminates() {
    mut entries := Vec::<(String, String)>::new()
    entries.push((String::from("KEY"), String::from("value")))
    (owners, pointers) := env_pointer_array(&entries)
    assert(owners.len() == 1, "one entry produces one owner")
    assert(pointers.len() == 2, "the array is NUL-terminated")
    assert(owners[0].len() == 9, "KEY=value is nine bytes")
  }

  #[test]
  fn spawn_wait_reports_exit_code() {
    match Command::new("/bin/sh").arg("-c").arg("exit 3").spawn() {
      Result::Ok(child) => match child.wait() {
        Result::Ok(status) => match status.code() {
          Option::Some(code) => assert(code == 3, "the exit code is the child's"),
          Option::None => panic("an exited child has a code"),
        },
        Result::Err(_) => panic("wait should succeed"),
      },
      Result::Err(_) => panic("spawning /bin/sh should succeed"),
    }
  }

  #[test]
  fn spawn_nonexistent_program_reports_error() {
    match Command::new("alcy-no-such-program-9f2c").spawn() {
      Result::Ok(_) => panic("a missing program cannot spawn"),
      Result::Err(_) => {}
    }
  }

  #[test]
  fn output_captures_streams_and_status() {
    match Command::new("/bin/sh").arg("-c").arg("printf alpha; printf beta 1>&2; exit 7").output() {
      Result::Ok(out) => {
        assert(bytes_eq_str(out.stdout.as_slice(), "alpha"), "stdout is captured")
        assert(bytes_eq_str(out.stderr.as_slice(), "beta"), "stderr is captured")
        match out.status.code() {
          Option::Some(code) => assert(code == 7, "the exit code comes through"),
          Option::None => panic("the child exited, not signalled"),
        }
      }
      Result::Err(_) => panic("the spawn should succeed"),
    }
  }

  #[test]
  fn output_applies_env_overlay_on_clear() {
    match Command::new("/bin/sh").arg("-c").arg("printf %s \"$ALCY_TEST_VAR\"").env(
      "ALCY_TEST_VAR",
      "fromtest",
    ).env_clear().output() {
      Result::Ok(out) => {
        assert(bytes_eq_str(out.stdout.as_slice(), "fromtest"), "the overlay reaches the child")
      }
      Result::Err(_) => panic("the spawn should succeed"),
    }
  }

  #[test]
  fn kill_stops_the_child() {
    match Command::new("/bin/sh").arg("-c").arg("while :; do :; done").spawn() {
      Result::Ok(child) => {
        _ := child.kill()
        match child.wait() {
          Result::Ok(status) => match status.signal() {
            Option::Some(sig) => assert(sig == 9, "the child died by SIGKILL"),
            Option::None => panic("the child died by signal"),
          },
          Result::Err(_) => panic("wait after kill should succeed"),
        }
      }
      Result::Err(_) => panic("the spawn should succeed"),
    }
  }
}
