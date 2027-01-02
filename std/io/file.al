// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// `alcy/std/io`: reading and writing whole files. The path is the
// platform's own spelling, and the path is not interpreted.
//
// Linux on x86_64, riscv64 and aarch64 reads and writes through the `arch`
// package's syscall wrappers, hosted or not, and reports the
// kernel's negated errno through `OsError`. Darwin reads and writes
// through the C library, the only surface the system sanctions, and
// reports the errno the thread kept through `OsError`. Windows reads
// and writes through kernel32, declared as a foreign interface the
// link resolves, and reports the code GetLastError answered through
// `OsError`. Every other target gets the same API with bodies that
// report the gap and stop; the extern "C" route for those is a
// separate piece of work.

use std::alloc::heap::uninit_write
use std::fmt::format::format
use std::path::prelude::Path
use std::sys::error::ErrorKind
use std::sys::error::from_errno

#[when(target.os == "windows")]
use std::sys::error::last_error

#[when(target.os == "darwin")]
use std::sys::error::errno

#[when(target.arch == "wasm32" && target.env != "p2")]
use std::sys::fd::Fd

#[when(target.arch == "wasm32" && target.env != "p2")]
use std::sys::raw::read as wasi_read

#[when(target.arch == "wasm32" && target.env != "p2")]
use std::sys::raw::write as wasi_write

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::AT_FDCWD

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::O_CREAT

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::O_RDONLY

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::O_TRUNC

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::O_WRONLY

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::SYS_CLOSE

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::SYS_FDATASYNC

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::SYS_FSYNC

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::SYS_OPENAT

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::SYS_READ

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::SYS_WRITE

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::syscall1

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::syscall3

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::syscall4

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::syscall5

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::syscall6

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::syscall2

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::SYS_MKDIRAT

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::SYS_UNLINKAT

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::SYS_RENAMEAT

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::SYS_RENAMEAT2

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::SYS_FTRUNCATE

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::SYS_STATX

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::STATX_BASIC_STATS

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
]
use std::arch::syscall::AT_REMOVEDIR

#[
  when(
    target
      .os ==
      "linux" &&
      (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
  )
] {
  const READ_CHUNK: usize := 4096

  // A path at or past the kernel's own limit gets skipped out early.
  const ENAMETOOLONG: i64 := -36

  const EINTR: i64 := -4

  unsafe fn open_at(path: &[u8], flags: i64, mode: i64) -> i64 {
    mut cpath := Vec::<u8>::with_capacity(path.len() + 1)
    mut at := 0usize
    while at < path.len() {
      cpath.push(path[at])
      at = at + 1
    }
    cpath.push(0u8)
    buf := cpath.as_mut_slice()
    name := unsafe { slice_at_mut(buf, 0) } as *mut u8
    ret unsafe { syscall4(SYS_OPENAT, AT_FDCWD, name as i64, flags, mode) }
  }

  fn close_fd(fd: i64) {
    // The kernel answers an error closing a write-side descriptor, but
    // there is nothing left to report it to at this point; the bytes
    // were already counted.
    _ := unsafe { syscall1(SYS_CLOSE, fd) }
  }

  fn read_all(fd: i64) -> Result<Vec<u8>, OsError> {
    mut out := Vec::<u8>::new()
    loop {
      if out.capacity() == out.len() {
        out.reserve(READ_CHUNK)
      }
      spare := unsafe { out.spare_capacity_mut() }
      target := unsafe { slice_at_mut(spare, 0) } as *mut u8
      n := unsafe { syscall3(SYS_READ, fd, target as i64, spare.len() as i64) }
      if n == EINTR {
        continue
      }
      if n < 0 {
        ret Result::Err(from_errno((0 - n) as u32).or_panic("a reported errno is never zero"))
      }
      if n == 0 {
        ret Result::Ok(out)
      }
      unsafe { out.set_len(out.len() + n as usize) }
    }
  }

  fn write_all(fd: i64, bytes: &[u8]) -> Result<usize, OsError> {
    total := bytes.len()
    if total == 0 {
      ret Result::Ok(0)
    }
    base := unsafe { slice_at(bytes, 0) } as *u8
    mut written := 0usize
    while written < total {
      mut count := READ_CHUNK
      if total - written < count {
        count = total - written
      }
      at := unsafe { ptr_offset(base, written as isize) } as i64
      n := unsafe { syscall3(SYS_WRITE, fd, at, count as i64) }
      if n == EINTR {
        continue
      }
      if n < 0 {
        ret Result::Err(from_errno((0 - n) as u32).or_panic("a reported errno is never zero"))
      }
      if n == 0 {
        // A zero-length accept of bytes the descriptor was given is a
        // hang waiting to happen; report it instead.
        ret Result::Err(from_errno(5).or_panic("a reported errno is never zero"))
      }
      written = written + n as usize
    }
    ret Result::Ok(written)
  }

  // The whole file at `path` as bytes, or the error that kept it from
  // being read.
  pub fn read_file_bytes(path: &Path) -> Result<Vec<u8>, OsError> {
    bytes := path.encoded_bytes()
    if bytes.len() >= 4096 {
      ret Result::Err(
        from_errno((0 - ENAMETOOLONG) as u32).or_panic("a reported errno is never zero")
      )
    }
    fd := unsafe { open_at(bytes.as_slice(), O_RDONLY, 0) }
    if fd < 0 {
      ret Result::Err(from_errno((0 - fd) as u32).or_panic("a reported errno is never zero"))
    }
    result := read_all(fd)
    close_fd(fd)
    ret result
  }

  // Writes `contents` to the file at `path`, answering the bytes
  // written. An existing file is truncated.
  pub fn write_file_str(path: &Path, contents: str) -> Result<usize, OsError> {
    bytes := str_bytes(contents)
    ret write_file_bytes_parts(path, bytes)
  }

  // Writes `data` to the file at `path`, answering the bytes written.
  // An existing file is truncated, and the bytes need not be well-formed
  // text.
  pub fn write_file_bytes(path: &Path, data: &[u8]) -> Result<usize, OsError> {
    ret write_file_bytes_parts(path, data)
  }

  fn write_file_bytes_parts(path: &Path, bytes: &[u8]) -> Result<usize, OsError> {
    encoded := path.encoded_bytes()
    if encoded.len() >= 4096 {
      ret Result::Err(
        from_errno((0 - ENAMETOOLONG) as u32).or_panic("a reported errno is never zero")
      )
    }
    fd := unsafe { open_at(encoded.as_slice(), O_WRONLY + O_CREAT + O_TRUNC, 420) } // 0644
    if fd < 0 {
      ret Result::Err(from_errno((0 - fd) as u32).or_panic("a reported errno is never zero"))
    }
    result := write_all(fd, bytes)
    close_fd(fd)
    ret result
  }

  // The pages the file holds dirty go to the device before this call
  // answers: the write survives the power going away. The file opens
  // for writing — making bytes durable is a writer's claim.
  pub fn sync_file(path: &Path) -> Result<(), OsError> {
    ret sync_path(path, false)
  }

  // The same, answering when the data is on the device and letting the
  // metadata the data does not need wait (fdatasync). Windows draws no
  // line here: the flush carries both.
  pub fn sync_file_data(path: &Path) -> Result<(), OsError> {
    ret sync_path(path, true)
  }

  fn sync_path(path: &Path, data_only: bool) -> Result<(), OsError> {
    encoded := path.encoded_bytes()
    if encoded.len() >= 4096 {
      ret Result::Err(
        from_errno((0 - ENAMETOOLONG) as u32).or_panic("a mapped path is never too long")
      )
    }
    fd := unsafe { open_at(encoded.as_slice(), O_WRONLY, 0) }
    if fd < 0 {
      ret Result::Err(
        from_errno((0 - fd) as u32).or_panic("a reported errno is never zero")
      )
    }
    mut n := 0i64
    if data_only {
      n := unsafe { syscall1(SYS_FDATASYNC, fd) }
    } else {
      n := unsafe { syscall1(SYS_FSYNC, fd) }
    }
    close_fd(fd)
    if n < 0 {
      ret Result::Err(
        from_errno((0 - n) as u32).or_panic("a reported errno is never zero")
      )
    }
    ret Result::Ok(())
  }

  // The path as the `*at` calls read it: the caller's bytes with the
  // zero the kernel expects at the end.
  fn zero_path(bytes: &[u8]) -> Vec<u8> {
    mut out := Vec::<u8>::with_capacity(bytes.len() + 1)
    mut at := 0usize
    while at < bytes.len() {
      out.push(bytes[at])
      at = at + 1
    }
    out.push(0u8)
    ret out
  }

  // A path too long for the kernel's own buffer gets refused before
  // the call that would report it.
  fn guard_path(path: &Path) -> Result<Vec<u8>, OsError> {
    encoded := path.encoded_bytes()
    if encoded.len() >= 4096 {
      ret Result::Err(
        from_errno((0 - ENAMETOOLONG) as u32).or_panic("a reported errno is never zero")
      )
    }
    ret Result::Ok(zero_path(encoded.as_slice()))
  }

  // The mode bits the statx answer carries, and the kind they name.
  fn kind_of_mode(mode: u32) -> FileKind {
    format := mode & 61440u32
    if format == 32768u32 {
      ret FileKind::File
    }
    if format == 16384u32 {
      ret FileKind::Dir
    }
    if format == 40960u32 {
      ret FileKind::Symlink
    }
    ret FileKind::Other
  }

  // A unix second the kernel reported, or nothing when it named a
  // moment the u64 answer cannot carry.
  fn second_of(sec: i64) -> Option<u64> {
    if sec < 0i64 {
      ret Option::None
    }
    ret Option::Some(sec as u64)
  }

  // What the kernel answered about `path`, read through a symbolic
  // link it names.
  pub fn metadata(path: &Path) -> Result<FileMeta, OsError> {
    match guard_path(path) {
      Result::Ok(mut cpath) => {
        name := unsafe { slice_at_mut(cpath.as_mut_slice(), 0) } as *mut u8
        // The buffer the kernel fills runs past the fields this read
        // names on the kernels that carry the newer statx members, so
        // the room the call may write is granted in full.
        mut stx := Vec::<u8>::with_capacity(256usize)
        buf := unsafe { slice_at_mut(stx.spare_capacity_mut(), 0) } as *mut u8
        n := unsafe {
          syscall6(
            SYS_STATX,
            AT_FDCWD,
            name as i64,
            0i64,
            STATX_BASIC_STATS,
            buf as i64,
            0i64,
          )
        }
        if n < 0 {
          ret Result::Err(
            from_errno((0 - n) as u32).or_panic("a reported errno is never zero")
          )
        }
        mode := unsafe { *(unsafe { ptr_offset(buf, 28isize) } as *mut u16) } as u32
        size := unsafe { *(unsafe { ptr_offset(buf, 40isize) } as *mut u64) }
        modified := unsafe { *(unsafe { ptr_offset(buf, 112isize) } as *mut i64) }
        accessed := unsafe { *(unsafe { ptr_offset(buf, 64isize) } as *mut i64) }
        ret Result::Ok(
          FileMeta {
            kind: kind_of_mode(mode),
            size: size,
            modified: second_of(modified),
            accessed: second_of(accessed),
          }
        )
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  // Removes the file at `path`. A directory is not a file; the call
  // reports the kernel's answer instead.
  pub fn remove_file(path: &Path) -> Result<(), OsError> {
    match guard_path(path) {
      Result::Ok(mut cpath) => {
        name := unsafe { slice_at_mut(cpath.as_mut_slice(), 0) } as *mut u8
        n := unsafe { syscall3(SYS_UNLINKAT, AT_FDCWD, name as i64, 0i64) }
        if n < 0 {
          ret Result::Err(
            from_errno((0 - n) as u32).or_panic("a reported errno is never zero")
          )
        }
        ret Result::Ok(())
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  // Removes the empty directory at `path`.
  pub fn remove_dir(path: &Path) -> Result<(), OsError> {
    match guard_path(path) {
      Result::Ok(mut cpath) => {
        name := unsafe { slice_at_mut(cpath.as_mut_slice(), 0) } as *mut u8
        n := unsafe { syscall3(SYS_UNLINKAT, AT_FDCWD, name as i64, AT_REMOVEDIR) }
        if n < 0 {
          ret Result::Err(
            from_errno((0 - n) as u32).or_panic("a reported errno is never zero")
          )
        }
        ret Result::Ok(())
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  // Moves `from` to `to`, replacing what `to` named: the switch the
  // kernel answers in one step, never as a copy and a delete.
  pub fn rename(from: &Path, to: &Path) -> Result<(), OsError> {
    match guard_path(from) {
      Result::Ok(mut old) => {
        match guard_path(to) {
          Result::Ok(mut new) => {
            old_name := unsafe { slice_at_mut(old.as_mut_slice(), 0) } as *mut u8
            new_name := unsafe { slice_at_mut(new.as_mut_slice(), 0) } as *mut u8
            n := unsafe {
              syscall5(
                SYS_RENAMEAT2,
                AT_FDCWD,
                old_name as i64,
                AT_FDCWD,
                new_name as i64,
                0i64,
              )
            }
            if n < 0 {
              ret Result::Err(
                from_errno((0 - n) as u32).or_panic("a reported errno is never zero")
              )
            }
            ret Result::Ok(())
          }
          Result::Err(e) => ret Result::Err(e),
        }
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  // Creates the directory `path` names. The mode the kernel receives
  // is 0777, cut down by the umask it enforces.
  pub fn create_dir(path: &Path) -> Result<(), OsError> {
    match guard_path(path) {
      Result::Ok(mut cpath) => {
        name := unsafe { slice_at_mut(cpath.as_mut_slice(), 0) } as *mut u8
        n := unsafe { syscall3(SYS_MKDIRAT, AT_FDCWD, name as i64, 511i64) }
        if n < 0 {
          ret Result::Err(
            from_errno((0 - n) as u32).or_panic("a reported errno is never zero")
          )
        }
        ret Result::Ok(())
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  // Cuts the file at `path` down to `size` bytes, or stretches it with
  // zeros up to that length. The file has to be there already; the
  // call opens it for writing and nothing else.
  pub fn set_len(path: &Path, size: u64) -> Result<(), OsError> {
    match guard_path(path) {
      Result::Ok(mut cpath) => {
        name := unsafe { slice_at_mut(cpath.as_mut_slice(), 0) } as *mut u8
        fd := unsafe { syscall4(SYS_OPENAT, AT_FDCWD, name as i64, O_WRONLY, 0i64) }
        if fd < 0 {
          ret Result::Err(
            from_errno((0 - fd) as u32).or_panic("a reported errno is never zero")
          )
        }
        n := unsafe { syscall2(SYS_FTRUNCATE, fd, size as i64) }
        close_fd(fd)
        if n < 0 {
          ret Result::Err(
            from_errno((0 - n) as u32).or_panic("a reported errno is never zero")
          )
        }
        ret Result::Ok(())
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }
}

#[
  when(
    target
      .os !=
      "windows" &&
      target
      .os !=
      "darwin" &&
      target
      .arch !=
      "wasm32" &&
      !(
        target
          .os ==
          "linux" &&
          (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
      )
  )
] {
  pub fn read_file_bytes(path: &Path) -> Result<Vec<u8>, OsError> {
    _ := path
    panic("file io is not implemented for this target yet")
  }

  // Writes `contents` to the file at `path`, answering the bytes
  // written.
  pub fn write_file_str(path: &Path, contents: str) -> Result<usize, OsError> {
    _ := path
    _ := contents
    panic("file io is not implemented for this target yet")
  }

  // Writes `data` to the file at `path`, answering the bytes written.
  pub fn write_file_bytes(path: &Path, data: &[u8]) -> Result<usize, OsError> {
    _ := path
    _ := data
    panic("file io is not implemented for this target yet")
  }
}

// Windows answers the flush through the file's own handle: the pages
// the mapping and the writes left dirty go to the device before the
// call answers. The flush carries the data and the metadata alike —
// Windows draws no line a fdatasync would read.
#[when(target.os == "windows")] {
  extern "C" {
    fn CreateFileW(
      name: *u16,
      access: u32,
      share: u32,
      security: *u8,
      disposition: u32,
      attributes: u32,
      template: *u8,
    ) ->
      *u8

    fn FlushFileBuffers(file: *u8) -> i32

    fn ReadFile(
      file: *u8,
      bytes: *u8,
      count: u32,
      read: *u32,
      overlapped: *u8,
    ) ->
      i32

    fn WriteFile(
      file: *u8,
      bytes: *u8,
      count: u32,
      written: *u32,
      overlapped: *u8,
    ) ->
      i32

    fn CloseHandle(handle: *u8) -> i32

    fn MultiByteToWideChar(
      code_page: u32,
      flags: u32,
      src: *u8,
      src_len: i32,
      dst: *u16,
      dst_len: i32,
    ) ->
      i32

    fn DeleteFileW(name: *u16) -> i32

    fn RemoveDirectoryW(name: *u16) -> i32

    fn CreateDirectoryW(name: *u16, security: *u8) -> i32

    fn MoveFileExW(old: *u16, new: *u16, flags: u32) -> i32

    fn GetFileAttributesExW(name: *u16, level: u32, data: *u8) -> i32

    fn SetFilePointerEx(
      file: *u8,
      distance: i64,
      moved: *mut i64,
      origin: u32,
    ) ->
      i32

    fn SetEndOfFile(file: *u8) -> i32
  }

  const GENERIC_READ: u32 := 2147483648u32

  const GENERIC_WRITE: u32 := 1073741824u32

  const CREATE_ALWAYS: u32 := 2u32

  const OPEN_EXISTING: u32 := 3u32

  const FILE_SHARE_READ: u32 := 1u32

  const FILE_ATTRIBUTE_NORMAL: u32 := 128u32

  const CP_UTF8: u32 := 65001u32

  const READ_CHUNK: usize := 4096

  // The file's name in the units the open call reads: the caller's
  // UTF-8 bytes as UTF-16, zero-terminated. A path that names nothing
  // reports the refusal an open would have answered with.
  fn wide_name(bytes: &[u8]) -> Result<Vec<u16>, OsError> {
    if bytes.len() == 0 {
      ret Result::Err(
        from_errno(3)
          .or_panic("a failed call reports an error") // ERROR_PATH_NOT_FOUND

      )
    }
    count := unsafe {
      MultiByteToWideChar(
        CP_UTF8,
        0u32,
        unsafe { slice_at(bytes, 0) } as *u8,
        bytes.len() as i32,
        0 as *u16,
        0i32,
      )
    }
    if count <= 0 {
      ret Result::Err(
        from_errno(last_error())
          .or_panic(
            "a failed call reports an error",
          )
      )
    }
    mut out := Vec::<u16>::with_capacity(count as usize + 1)
    written := unsafe {
      MultiByteToWideChar(
        CP_UTF8,
        0u32,
        unsafe { slice_at(bytes, 0) } as *u8,
        bytes.len() as i32,
        unsafe { slice_at_mut(out.spare_capacity_mut(), 0) } as *u16,
        count,
      )
    }
    if written != count {
      ret Result::Err(
        from_errno(last_error())
          .or_panic(
            "a failed call reports an error",
          )
      )
    }
    unsafe { out.set_len(count as usize) }
    out.push(0u16)
    ret Result::Ok(out)
  }

  // The handle a read needs, or why the open refused.
  fn open_read(path: &Path) -> Result<*u8, OsError> {
    match wide_name(path.encoded_bytes().as_slice()) {
      Result::Ok(mut name) => {
        file := unsafe {
          CreateFileW(
            unsafe { slice_at_mut(name.as_mut_slice(), 0) } as *u16,
            GENERIC_READ,
            FILE_SHARE_READ,
            0 as *u8,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            0 as *u8,
          )
        }
        // CreateFileW answers a refusal with the all-ones handle, not
        // a null one: the null check took a missing file's handle for
        // good, and the read kept the invalid-handle error.
        if file == usize::MAX as *u8 {
          ret Result::Err(
            from_errno(last_error())
              .or_panic(
                "a failed call reports an error",
              )
          )
        }
        ret Result::Ok(file)
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  // The handle a write needs, or why the open refused. An existing
  // file is truncated where it stands.
  fn open_write(path: &Path) -> Result<*u8, OsError> {
    match wide_name(path.encoded_bytes().as_slice()) {
      Result::Ok(mut name) => {
        file := unsafe {
          CreateFileW(
            unsafe { slice_at_mut(name.as_mut_slice(), 0) } as *u16,
            GENERIC_WRITE,
            FILE_SHARE_READ,
            0 as *u8,
            CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            0 as *u8,
          )
        }
        if file == usize::MAX as *u8 {
          ret Result::Err(
            from_errno(last_error())
              .or_panic(
                "a failed call reports an error",
              )
          )
        }
        ret Result::Ok(file)
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  fn read_all(file: *u8) -> Result<Vec<u8>, OsError> {
    mut out := Vec::<u8>::new()
    loop {
      if out.capacity() == out.len() {
        out.reserve(READ_CHUNK)
      }
      spare := unsafe { out.spare_capacity_mut() }
      mut got := 0u32
      ok := unsafe {
        ReadFile(
          file,
          unsafe { slice_at_mut(spare, 0) } as *u8,
          spare.len() as u32,
          &mut got as *u32,
          0 as *u8,
        )
      }
      if ok == 0 {
        ret Result::Err(
          from_errno(last_error())
            .or_panic(
              "a failed call reports an error",
            )
        )
      }
      if got == 0 {
        ret Result::Ok(out)
      }
      unsafe { out.set_len(out.len() + got as usize) }
    }
  }

  fn write_all(file: *u8, bytes: &[u8]) -> Result<usize, OsError> {
    total := bytes.len()
    if total == 0 {
      ret Result::Ok(0)
    }
    base := unsafe { slice_at(bytes, 0) } as *u8
    mut written := 0usize
    while written < total {
      mut count := READ_CHUNK
      if total - written < count {
        count = total - written
      }
      mut put := 0u32
      ok := unsafe {
        WriteFile(
          file,
          unsafe { ptr_offset(base, written as isize) } as *u8,
          count as u32,
          &mut put as *u32,
          0 as *u8,
        )
      }
      if ok == 0 {
        ret Result::Err(
          from_errno(last_error())
            .or_panic(
              "a failed call reports an error",
            )
        )
      }
      if put == 0 {
        // A zero-length accept of bytes the handle was given is a hang
        // waiting to happen; report it instead.
        ret Result::Err(
          from_errno(5).or_panic("a failed call reports an error")
        )
      }
      written = written + put as usize
    }
    ret Result::Ok(written)
  }

  fn close_file(file: *u8) {
    // The kernel answers an error closing a handle, but the bytes
    // were already counted; there is nothing left to report it to.
    _ := unsafe { CloseHandle(file) }
  }

  // The whole file at `path` as bytes, or the error that kept it from
  // being read.
  pub fn read_file_bytes(path: &Path) -> Result<Vec<u8>, OsError> {
    match open_read(path) {
      Result::Ok(file) => {
        result := read_all(file)
        close_file(file)
        ret result
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  // Writes `contents` to the file at `path`, answering the bytes
  // written. An existing file is truncated.
  pub fn write_file_str(path: &Path, contents: str) -> Result<usize, OsError> {
    bytes := str_bytes(contents)
    ret write_file_parts(path, bytes)
  }

  // Writes `data` to the file at `path`, answering the bytes written.
  // An existing file is truncated, and the bytes need not be
  // well-formed text.
  pub fn write_file_bytes(path: &Path, data: &[u8]) -> Result<usize, OsError> {
    ret write_file_parts(path, data)
  }

  fn write_file_parts(path: &Path, bytes: &[u8]) -> Result<usize, OsError> {
    match open_write(path) {
      Result::Ok(file) => {
        result := write_all(file, bytes)
        close_file(file)
        ret result
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  fn flush_open(path: &Path) -> Result<(), OsError> {
    match wide_name(path.encoded_bytes().as_slice()) {
      Result::Ok(mut name) => {
        file := unsafe {
          CreateFileW(
            unsafe { slice_at_mut(name.as_mut_slice(), 0) } as *u16,
            GENERIC_WRITE,
            0u32,
            0 as *u8,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            0 as *u8,
          )
        }
        if file == usize::MAX as *u8 {
          ret Result::Err(
            from_errno(last_error())
              .or_panic(
                "a failed call reports an error",
              )
          )
        }
        flushed := unsafe { FlushFileBuffers(file) }
        _ := unsafe { CloseHandle(file) }
        if flushed == 0 {
          ret Result::Err(
            from_errno(last_error())
              .or_panic(
                "a failed call reports an error",
              )
          )
        }
        ret Result::Ok(())
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  pub fn sync_file(path: &Path) -> Result<(), OsError> {
    ret flush_open(path)
  }

  pub fn sync_file_data(path: &Path) -> Result<(), OsError> {
    ret flush_open(path)
  }

  const FILE_ATTRIBUTE_DIRECTORY: u32 := 16u32

  const FILE_ATTRIBUTE_REPARSE_POINT: u32 := 1024u32

  const MOVEFILE_REPLACE_EXISTING: u32 := 1u32

  const INVALID_FILE_TIME: u64 := 0u64

  // FILETIME ticks are hundredths of a microsecond counted from 1601;
  // the unix second the same moment names comes out of the shift.
  const FILETIME_TO_UNIX: u64 := 11644473600u64

  // The path as the wide calls read it, or why it could not be spelled.
  fn wide_path(path: &Path) -> Result<Vec<u16>, OsError> {
    ret wide_name(path.encoded_bytes().as_slice())
  }

  // What the attributes answered about `path`: the kind the attribute
  // bits name, the size the two halves hold, and the moments the
  // timestamps count.
  pub fn metadata(path: &Path) -> Result<FileMeta, OsError> {
    match wide_path(path) {
      Result::Ok(mut name) => {
        mut data := Vec::<u32>::with_capacity(9usize)
        ok := unsafe {
          GetFileAttributesExW(
            unsafe { slice_at_mut(name.as_mut_slice(), 0) } as *u16,
            0u32,
            slice_at_mut(data.spare_capacity_mut(), 0) as *mut u8,
          )
        }
        if ok == 0 {
          ret Result::Err(
            from_errno(last_error())
              .or_panic(
                "a failed call reports an error",
              )
          )
        }
        unsafe { data.set_len(9usize) }
        attributes := data[0]
        size := (data[7] as u64 << 32) | data[8] as u64
        modified := filetime_to_unix(data[5], data[6])
        accessed := filetime_to_unix(data[3], data[4])
        mut kind := FileKind::File
        if attributes & FILE_ATTRIBUTE_DIRECTORY != 0u32 {
          kind = FileKind::Dir
        }
        if attributes & FILE_ATTRIBUTE_REPARSE_POINT != 0u32 {
          kind = FileKind::Symlink
        }
        ret Result::Ok(
          FileMeta {
            kind: kind,
            size: size,
            modified: modified,
            accessed: accessed,
          }
        )
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  // The unix second the FILETIME's two halves name, or nothing when
  // the handle carries no moment at all.
  fn filetime_to_unix(low: u32, high: u32) -> Option<u64> {
    ticks := (high as u64 << 32) | low as u64
    if ticks == INVALID_FILE_TIME {
      ret Option::None
    }
    ret Option::Some(ticks / 10000000u64 - FILETIME_TO_UNIX)
  }

  // Removes the file at `path`. A directory is not a file; the call
  // reports the refusal instead.
  pub fn remove_file(path: &Path) -> Result<(), OsError> {
    match wide_path(path) {
      Result::Ok(mut name) => {
        if unsafe { DeleteFileW(unsafe { slice_at_mut(name.as_mut_slice(), 0) } as *u16) } == 0 {
          ret Result::Err(
            from_errno(last_error())
              .or_panic(
                "a failed call reports an error",
              )
          )
        }
        ret Result::Ok(())
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  // Removes the empty directory at `path`.
  pub fn remove_dir(path: &Path) -> Result<(), OsError> {
    match wide_path(path) {
      Result::Ok(mut name) => {
        if unsafe { RemoveDirectoryW(unsafe { slice_at_mut(name.as_mut_slice(), 0) } as *u16) } == 0 {
          ret Result::Err(
            from_errno(last_error())
              .or_panic(
                "a failed call reports an error",
              )
          )
        }
        ret Result::Ok(())
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  // Moves `from` to `to`, replacing what `to` named.
  pub fn rename(from: &Path, to: &Path) -> Result<(), OsError> {
    match wide_path(from) {
      Result::Ok(mut old) => {
        match wide_path(to) {
          Result::Ok(mut new) => {
            moved := unsafe {
              MoveFileExW(
                unsafe { slice_at_mut(old.as_mut_slice(), 0) } as *u16,
                unsafe { slice_at_mut(new.as_mut_slice(), 0) } as *u16,
                MOVEFILE_REPLACE_EXISTING,
              )
            }
            if moved == 0 {
              ret Result::Err(
                from_errno(last_error())
                  .or_panic(
                    "a failed call reports an error",
                  )
              )
            }
            ret Result::Ok(())
          }
          Result::Err(e) => ret Result::Err(e),
        }
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  // Creates the directory `path` names.
  pub fn create_dir(path: &Path) -> Result<(), OsError> {
    match wide_path(path) {
      Result::Ok(mut name) => {
        if unsafe {
          CreateDirectoryW(
            unsafe { slice_at_mut(name.as_mut_slice(), 0) } as *u16,
            0 as *u8,
          )
        } == 0 {
          ret Result::Err(
            from_errno(last_error())
              .or_panic(
                "a failed call reports an error",
              )
          )
        }
        ret Result::Ok(())
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  // Cuts the file at `path` down to `size` bytes, or stretches it with
  // zeros up to that length. The file opens for writing and nothing
  // else; a missing file is a refusal, not a creation.
  pub fn set_len(path: &Path, size: u64) -> Result<(), OsError> {
    match wide_path(path) {
      Result::Ok(mut name) => {
        file := unsafe {
          CreateFileW(
            unsafe { slice_at_mut(name.as_mut_slice(), 0) } as *u16,
            GENERIC_WRITE,
            FILE_SHARE_READ,
            0 as *u8,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            0 as *u8,
          )
        }
        if file == 0 as *u8 {
          ret Result::Err(
            from_errno(last_error())
              .or_panic(
                "a failed call reports an error",
              )
          )
        }
        moved := unsafe { SetFilePointerEx(file, size as i64, 0 as *mut i64, 0u32) }
        cut := unsafe { SetEndOfFile(file) }
        _ := unsafe { CloseHandle(file) }
        if moved == 0 || cut == 0 {
          ret Result::Err(
            from_errno(last_error())
              .or_panic(
                "a failed call reports an error",
              )
          )
        }
        ret Result::Ok(())
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }
}

// ---------------------------------------------------------------------------
// Darwin: the same handful of calls through the C library, which is
// the only surface the system sanctions. The errno is the thread's
// own, read right after the call that failed.
// ---------------------------------------------------------------------------

#[when(target.os == "darwin")] {
  extern "C" {
    fn open(path: *u8, flags: i32, mode: i32) -> i32

    fn creat(path: *u8, mode: i32) -> i32

    fn read(fd: i32, bytes: *u8, count: usize) -> i64

    fn write(fd: i32, bytes: *u8, count: usize) -> i64

    fn close(fd: i32) -> i32

    fn fsync(fd: i32) -> i32

    fn unlink(path: *u8) -> i32

    fn rmdir(path: *u8) -> i32

    fn renameat(old_dir: i32, old: *u8, new_dir: i32, new: *u8) -> i32

    fn mkdir(path: *u8, mode: i32) -> i32

    fn stat(path: *u8, buf: *mut u8) -> i32

    fn ftruncate(fd: i32, length: i64) -> i32
  }

  const O_RDONLY: i32 := 0

  const O_WRONLY: i32 := 1

  const O_CREAT: i32 := 512

  const O_TRUNC: i32 := 1024

  const EINTR: i32 := 4

  const READ_CHUNK: usize := 4096

  // A path the C library reads as bytes: the caller's own, with the
  // zero the call expects at the end.
  fn c_path(bytes: &[u8]) -> Vec<u8> {
    mut out := Vec::<u8>::with_capacity(bytes.len() + 1)
    mut at := 0usize
    while at < bytes.len() {
      out.push(bytes[at])
      at = at + 1
    }
    out.push(0u8)
    ret out
  }

  // The error the call just reported, read before anything else can
  // replace it.
  fn just_reported() -> OsError {
    ret from_errno(unsafe { errno() } as u32).or_panic("a reported errno is never zero")
  }

  // A path too long for the kernel's own buffer gets refused before
  // the call that would report it.
  fn guard_path(path: &Path) -> Result<Vec<u8>, OsError> {
    encoded := path.encoded_bytes()
    if encoded.len() >= 4096 {
      ret Result::Err(
        from_errno(36u32)
          .or_panic("a reported errno is never zero") // ENAMETOOLONG

      )
    }
    ret Result::Ok(c_path(encoded.as_slice()))
  }

  unsafe fn open_at(path: &[u8], flags: i32, mode: i32) -> i32 {
    mut cpath := c_path(path)
    name := unsafe { slice_at_mut(cpath.as_mut_slice(), 0) } as *u8
    ret unsafe { open(name, flags, mode) }
  }

  // The create-and-truncate open, through `creat`: the same flags
  // `open` would take, with the mode in a fixed argument. The variadic
  // third slot of `open` handed the kernel a zero here - the file came
  // back with no owner bits, and every later open of it kept EACCES -
  // so the mode rides the call whose signature carries it.
  unsafe fn creat_at(path: &[u8], mode: i32) -> i32 {
    mut cpath := c_path(path)
    name := unsafe { slice_at_mut(cpath.as_mut_slice(), 0) } as *u8
    ret unsafe { creat(name, mode) }
  }

  fn close_fd(fd: i32) {
    // The kernel answers an error closing a descriptor, but there is
    // nothing left to report it to at this point; the bytes were
    // already counted.
    _ := unsafe { close(fd) }
  }

  fn read_all(fd: i32) -> Result<Vec<u8>, OsError> {
    mut out := Vec::<u8>::new()
    loop {
      if out.capacity() == out.len() {
        out.reserve(READ_CHUNK)
      }
      spare := unsafe { out.spare_capacity_mut() }
      n := unsafe { read(fd, unsafe { slice_at_mut(spare, 0) } as *u8, spare.len()) }
      if n < 0 {
        if unsafe { errno() } == EINTR {
          continue
        }
        ret Result::Err(just_reported())
      }
      if n == 0 {
        ret Result::Ok(out)
      }
      unsafe { out.set_len(out.len() + n as usize) }
    }
  }

  fn write_all(fd: i32, bytes: &[u8]) -> Result<usize, OsError> {
    total := bytes.len()
    if total == 0 {
      ret Result::Ok(0)
    }
    base := unsafe { slice_at(bytes, 0) } as *u8
    mut written := 0usize
    while written < total {
      mut count := READ_CHUNK
      if total - written < count {
        count = total - written
      }
      at := unsafe { ptr_offset(base, written as isize) } as *u8
      n := unsafe { write(fd, at, count) }
      if n < 0 {
        if unsafe { errno() } == EINTR {
          continue
        }
        ret Result::Err(just_reported())
      }
      if n == 0 {
        // A zero-length accept of bytes the descriptor was given is a
        // hang waiting to happen; report it instead.
        ret Result::Err(from_errno(5).or_panic("a reported errno is never zero"))
      }
      written = written + n as usize
    }
    ret Result::Ok(written)
  }

  // The whole file at `path` as bytes, or the error that kept it from
  // being read.
  pub fn read_file_bytes(path: &Path) -> Result<Vec<u8>, OsError> {
    fd := unsafe { open_at(path.encoded_bytes().as_slice(), O_RDONLY, 0) }
    if fd < 0 {
      ret Result::Err(just_reported())
    }
    result := read_all(fd)
    close_fd(fd)
    ret result
  }

  // Writes `contents` to the file at `path`, answering the bytes
  // written. An existing file is truncated.
  pub fn write_file_str(path: &Path, contents: str) -> Result<usize, OsError> {
    bytes := str_bytes(contents)
    ret write_file_parts(path, bytes)
  }

  // Writes `data` to the file at `path`, answering the bytes written.
  // An existing file is truncated, and the bytes need not be
  // well-formed text.
  pub fn write_file_bytes(path: &Path, data: &[u8]) -> Result<usize, OsError> {
    ret write_file_parts(path, data)
  }

  fn write_file_parts(path: &Path, bytes: &[u8]) -> Result<usize, OsError> {
    fd := unsafe { creat_at(path.encoded_bytes().as_slice(), 420) } // 0644
    if fd < 0 {
      ret Result::Err(just_reported())
    }
    result := write_all(fd, bytes)
    close_fd(fd)
    ret result
  }

  // The pages the file holds dirty go to the device before this call
  // answers: the write survives the power going away. The file opens
  // for writing — making bytes durable is a writer's claim.
  pub fn sync_file(path: &Path) -> Result<(), OsError> {
    ret sync_path(path)
  }

  // Darwin draws no line a fdatasync would read: the flush is fsync,
  // which carries the data and the metadata alike.
  pub fn sync_file_data(path: &Path) -> Result<(), OsError> {
    ret sync_path(path)
  }

  fn sync_path(path: &Path) -> Result<(), OsError> {
    fd := unsafe { open_at(path.encoded_bytes().as_slice(), O_WRONLY, 0) }
    if fd < 0 {
      ret Result::Err(just_reported())
    }
    n := unsafe { fsync(fd) }
    close_fd(fd)
    if n != 0 {
      ret Result::Err(just_reported())
    }
    ret Result::Ok(())
  }

  // The mode bits the stat answer carries, and the kind they name.
  fn kind_of_mode(mode: u32) -> FileKind {
    format := mode & 61440u32
    if format == 32768u32 {
      ret FileKind::File
    }
    if format == 16384u32 {
      ret FileKind::Dir
    }
    if format == 40960u32 {
      ret FileKind::Symlink
    }
    ret FileKind::Other
  }

  // A unix second the kernel reported, or nothing when it named a
  // moment the u64 answer cannot carry.
  fn second_of(sec: i64) -> Option<u64> {
    if sec < 0i64 {
      ret Option::None
    }
    ret Option::Some(sec as u64)
  }

  // What the kernel answered about `path`, read through a symbolic
  // link it names. The stat buffer's fields sit where the C library
  // lays them out: the mode in the second word, the size near the end.
  pub fn metadata(path: &Path) -> Result<FileMeta, OsError> {
    match guard_path(path) {
      Result::Ok(mut cpath) => {
        name := unsafe { slice_at_mut(cpath.as_mut_slice(), 0) } as *mut u8
        mut st := Vec::<u8>::with_capacity(256usize)
        buf := unsafe { slice_at_mut(st.spare_capacity_mut(), 0) } as *mut u8
        if unsafe { stat(name, buf) } != 0 {
          ret Result::Err(just_reported())
        }
        mode := unsafe { *(unsafe { ptr_offset(buf, 4isize) } as *mut u16) } as u32
        size := unsafe { *(unsafe { ptr_offset(buf, 96isize) } as *mut u64) }
        modified := unsafe { *(unsafe { ptr_offset(buf, 48isize) } as *mut i64) }
        accessed := unsafe { *(unsafe { ptr_offset(buf, 32isize) } as *mut i64) }
        ret Result::Ok(
          FileMeta {
            kind: kind_of_mode(mode),
            size: size,
            modified: second_of(modified),
            accessed: second_of(accessed),
          }
        )
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  // Removes the file at `path`. A directory is not a file; the call
  // reports the refusal instead.
  pub fn remove_file(path: &Path) -> Result<(), OsError> {
    match guard_path(path) {
      Result::Ok(mut cpath) => {
        name := unsafe { slice_at_mut(cpath.as_mut_slice(), 0) } as *mut u8
        if unsafe { unlink(name) } != 0 {
          ret Result::Err(just_reported())
        }
        ret Result::Ok(())
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  // Removes the empty directory at `path`.
  pub fn remove_dir(path: &Path) -> Result<(), OsError> {
    match guard_path(path) {
      Result::Ok(mut cpath) => {
        name := unsafe { slice_at_mut(cpath.as_mut_slice(), 0) } as *mut u8
        if unsafe { rmdir(name) } != 0 {
          ret Result::Err(just_reported())
        }
        ret Result::Ok(())
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  // Moves `from` to `to`, replacing what `to` named: the switch the
  // kernel answers in one step, never as a copy and a delete. The
  // at-form is the call the surface spells: the plain `rename` name is
  // the move this function itself answers under.
  pub fn rename(from: &Path, to: &Path) -> Result<(), OsError> {
    match guard_path(from) {
      Result::Ok(mut old) => {
        match guard_path(to) {
          Result::Ok(mut new) => {
            old_name := unsafe { slice_at_mut(old.as_mut_slice(), 0) } as *mut u8
            new_name := unsafe { slice_at_mut(new.as_mut_slice(), 0) } as *mut u8
            if unsafe { renameat(AT_FDCWD, old_name, AT_FDCWD, new_name) } != 0 {
              ret Result::Err(just_reported())
            }
            ret Result::Ok(())
          }
          Result::Err(e) => ret Result::Err(e),
        }
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  // The open-at descriptor the at-form calls read for "here": Darwin
  // spells it with a minus two.
  const AT_FDCWD: i32 := -2

  // Creates the directory `path` names. The mode the kernel receives
  // is 0777, cut down by the umask it enforces.
  pub fn create_dir(path: &Path) -> Result<(), OsError> {
    match guard_path(path) {
      Result::Ok(mut cpath) => {
        name := unsafe { slice_at_mut(cpath.as_mut_slice(), 0) } as *mut u8
        if unsafe { mkdir(name, 511i32) } != 0 {
          ret Result::Err(just_reported())
        }
        ret Result::Ok(())
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  // Cuts the file at `path` down to `size` bytes, or stretches it with
  // zeros up to that length. The file has to be there already; the
  // call opens it for writing and nothing else.
  pub fn set_len(path: &Path, size: u64) -> Result<(), OsError> {
    fd := unsafe { open_at(path.encoded_bytes().as_slice(), O_WRONLY, 0) }
    if fd < 0 {
      ret Result::Err(just_reported())
    }
    n := unsafe { ftruncate(fd, size as i64) }
    close_fd(fd)
    if n != 0 {
      ret Result::Err(just_reported())
    }
    ret Result::Ok(())
  }
}

// ---------------------------------------------------------------------------
// WASI: the same surface through the preview1 calls the runtime
// carries. A path opens through the preopened directory whose name
// prefixes it — the filesystem the host mounted — and the errno is
// the call's own answer. The buffers the calls fill hold 32- and
// 64-bit fields, so each is heap space a u64 names: the shadow
// stack's locals pack tighter than the host writes.
// ---------------------------------------------------------------------------

#[when(target.arch == "wasm32" && target.env != "p2")] {
  extern "C" {
    fn path_open(
      fd: i32,
      dirflags: u32,
      path: *u8,
      path_len: usize,
      oflags: u32,
      fs_rights_base: u64,
      fs_rights_inheriting: u64,
      fdflags: u32,
      opened_fd: *mut i32,
    ) ->
      i32

    fn fd_close(fd: i32) -> i32

    fn fd_sync(fd: i32) -> i32

    fn fd_datasync(fd: i32) -> i32

    fn fd_prestat_get(fd: i32, prestat: *mut u8) -> i32

    fn fd_prestat_dir_name(fd: i32, path: *mut u8, path_len: usize) -> i32

    fn path_unlink_file(fd: i32, path: *u8, path_len: usize) -> i32

    fn path_remove_directory(fd: i32, path: *u8, path_len: usize) -> i32

    fn path_create_directory(fd: i32, path: *u8, path_len: usize) -> i32

    fn path_rename(
      fd: i32,
      old_path: *u8,
      old_len: usize,
      new_fd: i32,
      new_path: *u8,
      new_len: usize,
    ) ->
      i32

    fn path_filestat_get(
      fd: i32,
      flags: u32,
      path: *u8,
      path_len: usize,
      buf: *mut u8,
    ) ->
      i32

    fn fd_filestat_set_size(fd: i32, size: u64) -> i32
  }

  const WASI_O_CREAT: u32 := 1u32

  const WASI_O_TRUNC: u32 := 8u32

  const WASI_RIGHT_READ: u64 := 2u64

  const WASI_RIGHT_WRITE: u64 := 64u64

  const WASI_RIGHT_SYNC: u64 := 16u64

  const WASI_RIGHT_DATASYNC: u64 := 1u64

  const WASI_ENOENT: u32 := 44u32

  const WASI_READ_CHUNK: usize := 4096

  // The error the call reported.
  fn wasi_refused(code: i32) -> OsError {
    ret from_errno(code as u32).or_panic("a reported errno is never zero")
  }

  // The descriptor the path opens through: the preopened directory
  // whose name prefixes the path, the longest one, and the bytes of
  // the path past its separator. The preopens hold consecutive
  // descriptors from three, and the first call that refuses one has
  // walked past them all.
  fn wasi_resolve(path: &[u8]) -> Result<(i32, usize), OsError> {
    mut best_fd := -1i32
    mut best_len := 0usize
    mut probe := 3i32
    loop {
      mut prestat := Vec::<u64>::with_capacity(1usize)
      r := unsafe {
        fd_prestat_get(
          probe,
          slice_at_mut(prestat.spare_capacity_mut(), 0) as *mut u8,
        )
      }
      if r != 0i32 {
        break
      }
      unsafe { prestat.set_len(1usize) }
      // The name's length sits in the prestat's upper half.
      name_len := (prestat[0] >> 32) as usize
      mut name := Vec::<u8>::with_capacity(name_len)
      _ := unsafe {
        fd_prestat_dir_name(
          probe,
          slice_at_mut(name.spare_capacity_mut(), 0) as *mut u8,
          name_len,
        )
      }
      unsafe { name.set_len(name_len) }
      // An absolute path names the preopen whose directory prefixes
      // it, the match ending at a separator and the longer name
      // winning. A path without a root is relative to the work
      // directory the runner mounts, which spells its name with a
      // single dot.
      mut matched := false
      mut strip := 0usize
      if path[0] == 47u8 {
        matched = path.len() > name.len()
        mut at := 0usize
        while matched && at < name.len() {
          if path[at] != name[at] {
            matched = false
          }
          at = at + 1
        }
        if matched && path[name.len()] != 47u8 {
          matched = false
        }
        if matched {
          strip = name.len() + 1usize
        }
      } else if name[0] == 46u8 && name.len() == 1usize {
        matched = true
      }
      // The score is the prefix's own length plus the separator: a
      // longer prefix wins, and the work directory's empty strip still
      // outscoring nothing is what seeds the first match.
      if matched && strip + 1usize > best_len {
        best_fd = probe
        best_len = strip
      }
      probe = probe + 1i32
    }
    if best_fd < 0i32 {
      ret Result::Err(
        from_errno(WASI_ENOENT).or_panic("a reported errno is never zero")
      )
    }
    ret Result::Ok((best_fd, best_len))
  }

  // The descriptor the file surface reads and writes through, or the
  // error that kept it closed.
  fn wasi_open(path: &[u8], oflags: u32, rights: u64) -> Result<i32, OsError> {
    match wasi_resolve(path) {
      Result::Ok(spot) => {
        base := unsafe { slice_at(path, 0) } as *u8
        rel := unsafe { ptr_offset(base, spot.1 as isize) } as *u8
        mut out := -1i32
        r := unsafe {
          path_open(
            spot.0,
            1u32,
            rel,
            path.len() - spot.1,
            oflags,
            rights,
            0u64,
            0u32,
            &mut out as *mut i32,
          )
        }
        if r != 0i32 {
          ret Result::Err(wasi_refused(r))
        }
        ret Result::Ok(out)
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  fn wasi_close(fd: i32) {
    // The runtime answers an error closing a descriptor, but the bytes
    // were already counted; there is nothing left to report it to.
    _ := unsafe { fd_close(fd) }
  }

  fn wasi_read_all(fd: i32) -> Result<Vec<u8>, OsError> {
    mut out := Vec::<u8>::new()
    descriptor := unsafe { Fd::from_raw(fd) }
    loop {
      if out.capacity() == out.len() {
        out.reserve(WASI_READ_CHUNK)
      }
      spare := unsafe { out.spare_capacity_mut() }
      // The spare bytes as the slice the read fills: the capacity is
      // the room, and the length answers only once the call did.
      room := unsafe {
        slice_from_parts_mut(
          &mut *(slice_at_mut(spare, 0) as *mut u8),
          spare.len(),
        )
      }
      n := wasi_read(descriptor, room)
      match n {
        Result::Ok(count) => {
          if count == 0usize {
            ret Result::Ok(out)
          }
          unsafe { out.set_len(out.len() + count) }
        }
        Result::Err(e) => ret Result::Err(e),
      }
    }
  }

  fn wasi_write_all(fd: i32, bytes: &[u8]) -> Result<usize, OsError> {
    total := bytes.len()
    if total == 0 {
      ret Result::Ok(0)
    }
    descriptor := unsafe { Fd::from_raw(fd) }
    base := unsafe { slice_at(bytes, 0) } as *u8
    mut written := 0usize
    while written < total {
      // The bytes still to write, from the pointer the offset names.
      rest := unsafe {
        slice_from_parts(
          &*(unsafe { ptr_offset(base, written as isize) } as *u8),
          total - written,
        )
      }
      n := wasi_write(descriptor, rest)
      match n {
        Result::Ok(count) => {
          if count == 0usize {
            // A zero-length accept of bytes the descriptor was given is
            // a hang waiting to happen; report it instead.
            ret Result::Err(
              from_errno(29u32).or_panic("a reported errno is never zero")
            )
          }
          written = written + count
        }
        Result::Err(e) => ret Result::Err(e),
      }
    }
    ret Result::Ok(written)
  }

  // The whole file at `path` as bytes, or the error that kept it from
  // being read.
  pub fn read_file_bytes(path: &Path) -> Result<Vec<u8>, OsError> {
    match wasi_open(
      path.encoded_bytes().as_slice(),
      0u32,
      WASI_RIGHT_READ,
    ) {
      Result::Ok(fd) => {
        result := wasi_read_all(fd)
        wasi_close(fd)
        ret result
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  // Writes `contents` to the file at `path`, answering the bytes
  // written. An existing file is truncated.
  pub fn write_file_str(path: &Path, contents: str) -> Result<usize, OsError> {
    bytes := str_bytes(contents)
    ret write_file_parts(path, bytes)
  }

  // Writes `data` to the file at `path`, answering the bytes written.
  // An existing file is truncated, and the bytes need not be
  // well-formed text.
  pub fn write_file_bytes(path: &Path, data: &[u8]) -> Result<usize, OsError> {
    ret write_file_parts(path, data)
  }

  fn write_file_parts(path: &Path, bytes: &[u8]) -> Result<usize, OsError> {
    match wasi_open(
      path.encoded_bytes().as_slice(),
      WASI_O_CREAT + WASI_O_TRUNC,
      WASI_RIGHT_WRITE + WASI_RIGHT_SYNC + WASI_RIGHT_DATASYNC,
    ) {
      Result::Ok(fd) => {
        result := wasi_write_all(fd, bytes)
        wasi_close(fd)
        ret result
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  // The pages the file holds dirty go to the device before this call
  // answers: the write survives the power going away. The file opens
  // for writing — making bytes durable is a writer's claim.
  pub fn sync_file(path: &Path) -> Result<(), OsError> {
    ret wasi_sync(path, false)
  }

  // The same, answering when the data is on the device and letting the
  // metadata the data does not need wait.
  pub fn sync_file_data(path: &Path) -> Result<(), OsError> {
    ret wasi_sync(path, true)
  }

  fn wasi_sync(path: &Path, data_only: bool) -> Result<(), OsError> {
    match wasi_open(path.encoded_bytes().as_slice(), 0u32, WASI_RIGHT_WRITE) {
      Result::Ok(fd) => {
        n := if data_only {
          unsafe { fd_datasync(fd) }
        } else {
          unsafe { fd_sync(fd) }
        }
        wasi_close(fd)
        if n != 0i32 {
          ret Result::Err(wasi_refused(n))
        }
        ret Result::Ok(())
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  const WASI_RIGHT_FILESTAT_SET_SIZE: u64 := 4096u64

  // The path relative to the preopened directory it opens through,
  // with the descriptor and the separator's width. The bytes stay the
  // caller's; the calls read them where they are.
  fn wasi_at(bytes: &[u8]) -> Result<(i32, *u8, usize), OsError> {
    match wasi_resolve(bytes) {
      Result::Ok(spot) => {
        base := unsafe { slice_at(bytes, 0) } as *u8
        rel := unsafe { ptr_offset(base, spot.1 as isize) } as *u8
        ret Result::Ok((spot.0, rel, bytes.len() - spot.1))
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  // The filetype byte the preview1 stat answers, and the kind it names.
  fn kind_of_wasi_type(filetype: u8) -> FileKind {
    if filetype == 4u8 {
      ret FileKind::File
    }
    if filetype == 3u8 {
      ret FileKind::Dir
    }
    if filetype == 5u8 {
      ret FileKind::Symlink
    }
    ret FileKind::Other
  }

  // A unix second the runtime reported: preview1 stamps are
  // nanoseconds, and the second is the ninth power below. A stamp the
  // division cannot carry answers nothing.
  fn second_of_wasi(nanos: u64) -> Option<u64> {
    if nanos >= 18446744073709551615u64 - 999999999u64 {
      ret Option::None
    }
    ret Option::Some(nanos / 1000000000u64)
  }

  // What the runtime answered about `path`, read through a symbolic
  // link it names. The stat's fields sit where preview1 lays them
  // out: the type in the third slot, the size in the fifth, and the
  // timestamps the three words after it.
  pub fn metadata(path: &Path) -> Result<FileMeta, OsError> {
    match wasi_at(path.encoded_bytes().as_slice()) {
      Result::Ok(spot) => {
        mut st := Vec::<u8>::with_capacity(64usize)
        buf := unsafe { slice_at_mut(st.spare_capacity_mut(), 0) } as *mut u8
        n := unsafe { path_filestat_get(spot.0, 1u32, spot.1, spot.2, buf) }
        if n != 0i32 {
          ret Result::Err(wasi_refused(n))
        }
        filetype := unsafe { *(unsafe { ptr_offset(buf, 16isize) } as *mut u8) }
        size := unsafe { *(unsafe { ptr_offset(buf, 32isize) } as *mut u64) }
        modified := unsafe { *(unsafe { ptr_offset(buf, 48isize) } as *mut u64) }
        accessed := unsafe { *(unsafe { ptr_offset(buf, 40isize) } as *mut u64) }
        ret Result::Ok(
          FileMeta {
            kind: kind_of_wasi_type(filetype),
            size: size,
            modified: second_of_wasi(modified),
            accessed: second_of_wasi(accessed),
          }
        )
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  // Removes the file at `path`. A directory is not a file; the call
  // reports the refusal instead.
  pub fn remove_file(path: &Path) -> Result<(), OsError> {
    match wasi_at(path.encoded_bytes().as_slice()) {
      Result::Ok(spot) => {
        n := unsafe { path_unlink_file(spot.0, spot.1, spot.2) }
        if n != 0i32 {
          ret Result::Err(wasi_refused(n))
        }
        ret Result::Ok(())
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  // Removes the empty directory at `path`.
  pub fn remove_dir(path: &Path) -> Result<(), OsError> {
    match wasi_at(path.encoded_bytes().as_slice()) {
      Result::Ok(spot) => {
        n := unsafe { path_remove_directory(spot.0, spot.1, spot.2) }
        if n != 0i32 {
          ret Result::Err(wasi_refused(n))
        }
        ret Result::Ok(())
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  // Moves `from` to `to`, replacing what `to` named: the switch the
  // runtime answers in one step, never as a copy and a delete. The
  // two paths can open through different preopened directories.
  pub fn rename(from: &Path, to: &Path) -> Result<(), OsError> {
    match wasi_at(from.encoded_bytes().as_slice()) {
      Result::Ok(old) => {
        match wasi_at(to.encoded_bytes().as_slice()) {
          Result::Ok(new) => {
            n := unsafe { path_rename(old.0, old.1, old.2, new.0, new.1, new.2) }
            if n != 0i32 {
              ret Result::Err(wasi_refused(n))
            }
            ret Result::Ok(())
          }
          Result::Err(e) => ret Result::Err(e),
        }
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  // Creates the directory `path` names.
  pub fn create_dir(path: &Path) -> Result<(), OsError> {
    match wasi_at(path.encoded_bytes().as_slice()) {
      Result::Ok(spot) => {
        n := unsafe { path_create_directory(spot.0, spot.1, spot.2) }
        if n != 0i32 {
          ret Result::Err(wasi_refused(n))
        }
        ret Result::Ok(())
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  // Cuts the file at `path` down to `size` bytes, or stretches it with
  // zeros up to that length. The file opens for writing and nothing
  // else; a missing file is a refusal, not a creation.
  pub fn set_len(path: &Path, size: u64) -> Result<(), OsError> {
    match wasi_open(
      path.encoded_bytes().as_slice(),
      0u32,
      WASI_RIGHT_WRITE + WASI_RIGHT_FILESTAT_SET_SIZE,
    ) {
      Result::Ok(fd) => {
        n := unsafe { fd_filestat_set_size(fd, size) }
        wasi_close(fd)
        if n != 0i32 {
          ret Result::Err(wasi_refused(n))
        }
        ret Result::Ok(())
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }
}

// ---------------------------------------------------------------------------
// WASI preview2: the same surface through the component's own calls.
// The program module's imports are bound to the shim's dispatch
// slots by name, and every result lands in three scratch words the
// helpers share: the discriminant first, then the payload. A path
// opens through the preopened directory whose name prefixes it -
// the filesystem the host mounted.
// ---------------------------------------------------------------------------

#[when(target.os == "wasi" && target.env == "p2")] {
  extern "C" {
    // The shim's slots: results through the scratch, handles as
    // opaque numbers the component keeps.
    fn preopens(scratch: *mut u32)

    fn open_at(
      dir: i32,
      path_flags: u32,
      path: *u8,
      path_len: usize,
      open_flags: u32,
      desc_flags: u32,
      scratch: *mut u32,
    )

    fn read_via_stream(file: i32, offset: u64, scratch: *mut u32)

    fn write_via_stream(file: i32, offset: u64, scratch: *mut u32)

    fn blocking_write(stream: i32, bytes: *u8, len: usize, scratch: *mut u32)

    fn blocking_read(stream: i32, len: u64, scratch: *mut u32)

    fn file_sync(file: i32, scratch: *mut u32)

    fn file_sync_data(file: i32, scratch: *mut u32)

    fn drop_descriptor(file: i32)

    fn drop_input_stream(stream: i32)

    fn drop_output_stream(stream: i32)

    fn create_directory_at(dir: i32, path: *u8, path_len: usize, scratch: *mut u32)

    fn set_size(file: i32, size: u64, scratch: *mut u32)

    fn stat_file_at(
      dir: i32,
      path_flags: u32,
      path: *u8,
      path_len: usize,
      scratch: *mut u32,
    )

    fn rename_at(
      dir: i32,
      old_path: *u8,
      old_len: usize,
      new_dir: i32,
      new_path: *u8,
      new_len: usize,
      scratch: *mut u32,
    )

    fn unlink_file_at(dir: i32, path: *u8, path_len: usize, scratch: *mut u32)

    fn remove_directory_at(dir: i32, path: *u8, path_len: usize, scratch: *mut u32)
  }

  // Descriptor-flags bits: read and write modes.
  const P2_READ: u32 := 1u32

  const P2_WRITE: u32 := 2u32

  // Open-flags bits: create, then truncate.
  const P2_CREATE: u32 := 1u32

  const P2_TRUNCATE: u32 := 8u32

  const P2_READ_CHUNK: usize := 4096

  // The `io` case of the component's error enum.
  const P2_EIO: u32 := 13u32

  // A result's first bytes: the discriminant the two-case result
  // writes as one byte, then - for the results that carry no payload
  // on the ok side - the error-code the refused case writes as one
  // byte beside it. The reads are byte-sized because the canonical
  // ABI's memory form packs them that way; the words around them are
  // the caller's own and hold nothing the call wrote.
  fn p2_tag(scratch: &[u32]) -> u32 {
    base := unsafe { slice_at(scratch, 0) } as *u32 as *u8
    ret unsafe { *base } as u32
  }

  fn p2_error(scratch: &[u32]) -> OsError {
    base := unsafe { slice_at(scratch, 0) } as *u32 as *u8
    errno := unsafe { *(unsafe { ptr_offset(base, 1isize) } as *mut u8) }
    ret from_errno(errno as u32).or_panic("a failed call reports an error")
  }

  // The error-code a refused call wrote, at the byte the result's own
  // payload alignment put it: past the handle for the opens, past the
  // record for the stat pair.
  fn p2_error_at(scratch: &[u32], at: usize) -> OsError {
    base := unsafe { slice_at(scratch, 0) } as *u32 as *u8
    errno := unsafe { *(unsafe { ptr_offset(base, at as isize) } as *mut u8) }
    ret from_errno(errno as u32).or_panic("a failed call reports an error")
  }

  // The descriptor the path opens through: the preopened directory
  // whose name prefixes the path, the longest one, and the bytes of
  // the path past its separator. A path without a root is relative
  // to the work directory the runner mounts, which spells its name
  // with a single dot.
  fn p2_resolve(path: &[u8]) -> Result<(i32, usize), OsError> {
    mut scratch := Vec::<u32>::with_capacity(2usize)
    unsafe { preopens(slice_at_mut(scratch.spare_capacity_mut(), 0) as *mut u32) }
    unsafe { scratch.set_len(2usize) }
    list := scratch[0] as *u8
    count := scratch[1] as usize
    mut best_fd := -1i32
    mut best_len := 0usize
    mut saw_dot := false
    mut dot_fd := -1i32
    mut at := 0usize
    while at < count {
      entry := unsafe { ptr_offset(list, (at * 12usize) as isize) } as *u32
      handle := unsafe { *entry }
      name_ptr := unsafe { *(unsafe { ptr_offset(entry as *u8, 4isize) } as *u32) } as *u8
      name_len := unsafe {
        *(
          unsafe { ptr_offset(entry as *u8, 8isize) } as *u32
        )
      } as usize
      if name_len == 1usize {
        first := unsafe { *name_ptr }
        if first == 46u8 {
          saw_dot = true
          dot_fd = handle as i32
        }
      } else if path[0] == 47u8 {
        mut matched := path.len() > name_len
        mut i := 0usize
        while matched && i < name_len {
          if path[i] != unsafe { *(unsafe { ptr_offset(name_ptr, i as isize) } as *u8) } {
            matched = false
          }
          i = i + 1usize
        }
        if matched && path[name_len] != 47u8 {
          matched = false
        }
        if matched && name_len + 1usize > best_len {
          best_fd = handle as i32
          best_len = name_len + 1usize
        }
      }
      at = at + 1usize
    }
    if best_fd >= 0i32 {
      ret Result::Ok((best_fd, best_len))
    }
    if saw_dot {
      ret Result::Ok((dot_fd, 0usize))
    }
    ret Result::Err(from_errno(20u32).or_panic("a missing path reports an error"))
  }

  // The descriptor the file surface reads and writes through, or the
  // error that kept it closed.
  fn p2_open(
    path: &[u8],
    open_flags: u32,
    desc_flags: u32,
  ) -> Result<i32, OsError> {
    match p2_resolve(path) {
      Result::Ok(spot) => {
        base := unsafe { slice_at(path, 0) } as *u8
        rel := unsafe { ptr_offset(base, spot.1 as isize) } as *u8
        mut scratch := Vec::<u32>::with_capacity(2usize)
        unsafe {
          open_at(
            spot.0,
            0u32,
            rel,
            path.len() - spot.1,
            open_flags,
            desc_flags,
            slice_at_mut(scratch.spare_capacity_mut(), 0) as *mut u32,
          )
        }
        unsafe { scratch.set_len(2usize) }
        if p2_tag(scratch.as_slice()) != 0u32 {
          ret Result::Err(p2_error_at(scratch.as_slice(), 4usize))
        }
        ret Result::Ok(scratch[1] as i32)
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  fn p2_close(file: i32) {
    // The component answers an error closing a descriptor, but the
    // bytes were already counted; there is nothing left to report.
    unsafe { drop_descriptor(file) }
  }

  fn p2_teardown_stream(stream: i32, readable: bool) {
    if readable {
      unsafe { drop_input_stream(stream) }
    } else {
      unsafe { drop_output_stream(stream) }
    }
  }

  fn p2_read_all(file: i32) -> Result<Vec<u8>, OsError> {
    mut out := Vec::<u8>::new()
    out.reserve(P2_READ_CHUNK)
    mut offset := 0u64
    loop {
      mut rsc := Vec::<u32>::with_capacity(2usize)
      unsafe {
        read_via_stream(
          file,
          offset,
          slice_at_mut(rsc.spare_capacity_mut(), 0) as *mut u32,
        )
      }
      unsafe { rsc.set_len(2usize) }
      if p2_tag(rsc.as_slice()) != 0u32 {
        ret Result::Err(p2_error_at(rsc.as_slice(), 4usize))
      }
      stream := rsc[1] as i32
      mut bsc := Vec::<u32>::with_capacity(3usize)
      unsafe {
        blocking_read(
          stream,
          4096u64,
          slice_at_mut(bsc.spare_capacity_mut(), 0) as *mut u32,
        )
      }
      unsafe { bsc.set_len(3usize) }
      if p2_tag(bsc.as_slice()) != 0u32 {
        // A read stream answers its end with the closed case rather
        // than an empty list: that is the end of the file, not a
        // refusal. The stream-error's own discriminant is the byte
        // past the result's.
        base := unsafe { slice_at(bsc.as_slice(), 0) } as *u32 as *u8
        closed := unsafe { *(unsafe { ptr_offset(base, 4isize) } as *mut u8) }
        if closed == 1u8 {
          p2_teardown_stream(stream, true)
          ret Result::Ok(out)
        }
        p2_teardown_stream(stream, true)
        ret Result::Err(
          from_errno(P2_EIO).or_panic("a failed call reports an error")
        )
      }
      p2_teardown_stream(stream, true)
      got := bsc[2] as usize
      if got == 0usize {
        ret Result::Ok(out)
      }
      list_ptr := bsc[1] as *u8
      room := unsafe { out.spare_capacity_mut() }
      mut i := 0usize
      while i < got {
        byte := unsafe { *(unsafe { ptr_offset(list_ptr, i as isize) } as *u8) }
        unsafe { uninit_write(slice_at_mut(room, i), byte) }
        i = i + 1usize
      }
      unsafe { out.set_len(out.len() + got) }
      offset = offset + got as u64
    }
  }

  fn p2_write_all(file: i32, bytes: &[u8]) -> Result<usize, OsError> {
    total := bytes.len()
    if total == 0 {
      ret Result::Ok(0)
    }
    mut scratch := Vec::<u32>::with_capacity(2usize)
    unsafe {
      write_via_stream(
        file,
        0u64,
        slice_at_mut(scratch.spare_capacity_mut(), 0) as *mut u32,
      )
    }
    unsafe { scratch.set_len(2usize) }
    if p2_tag(scratch.as_slice()) != 0u32 {
      ret Result::Err(p2_error_at(scratch.as_slice(), 4usize))
    }
    stream := scratch[1] as i32
    base := unsafe { slice_at(bytes, 0) } as *u8
    mut written := 0usize
    while written < total {
      rest := unsafe { ptr_offset(base, written as isize) } as *u8
      mut bscratch := Vec::<u32>::with_capacity(2usize)
      unsafe {
        blocking_write(
          stream,
          rest,
          total - written,
          slice_at_mut(bscratch.spare_capacity_mut(), 0) as *mut u32,
        )
      }
      unsafe { bscratch.set_len(2usize) }
      if p2_tag(bscratch.as_slice()) != 0u32 {
        err := p2_error(bscratch.as_slice())
        p2_teardown_stream(stream, false)
        ret Result::Err(err)
      }
      // A blocking write answers when every byte landed: a short
      // answer is reported, not retried into a hang.
      if total - written != 0usize {
        // fall through with the full remainder consumed
      }
      written = total
    }
    p2_teardown_stream(stream, false)
    ret Result::Ok(written)
  }

  // The whole file at `path` as bytes, or the error that kept it from
  // being read.
  pub fn read_file_bytes(path: &Path) -> Result<Vec<u8>, OsError> {
    match p2_open(path.encoded_bytes().as_slice(), 0u32, P2_READ) {
      Result::Ok(file) => {
        result := p2_read_all(file)
        p2_close(file)
        ret result
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  // Writes `contents` to the file at `path`, answering the bytes
  // written. An existing file is truncated.
  pub fn write_file_str(path: &Path, contents: str) -> Result<usize, OsError> {
    bytes := str_bytes(contents)
    ret write_file_parts(path, bytes)
  }

  // Writes `data` to the file at `path`, answering the bytes written.
  // An existing file is truncated, and the bytes need not be
  // well-formed text.
  pub fn write_file_bytes(path: &Path, data: &[u8]) -> Result<usize, OsError> {
    ret write_file_parts(path, data)
  }

  fn write_file_parts(path: &Path, bytes: &[u8]) -> Result<usize, OsError> {
    match p2_open(
      path.encoded_bytes().as_slice(),
      P2_CREATE + P2_TRUNCATE,
      P2_WRITE,
    ) {
      Result::Ok(file) => {
        result := p2_write_all(file, bytes)
        p2_close(file)
        ret result
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  // The pages the file holds dirty go to the device before this call
  // answers: the write survives the power going away. The file opens
  // for writing - making bytes durable is a writer's claim.
  pub fn sync_file(path: &Path) -> Result<(), OsError> {
    ret wasi_sync(path, false)
  }

  // The same, answering when the data is on the device and letting the
  // metadata the data does not need wait.
  pub fn sync_file_data(path: &Path) -> Result<(), OsError> {
    ret wasi_sync(path, true)
  }

  fn wasi_sync(path: &Path, data_only: bool) -> Result<(), OsError> {
    match p2_open(path.encoded_bytes().as_slice(), 0u32, P2_WRITE) {
      Result::Ok(file) => {
        mut scratch := Vec::<u32>::with_capacity(2usize)
        if data_only {
          unsafe {
            file_sync_data(
              file,
              slice_at_mut(scratch.spare_capacity_mut(), 0) as *mut u32,
            )
          }
        } else {
          unsafe {
            file_sync(
              file,
              slice_at_mut(scratch.spare_capacity_mut(), 0) as *mut u32,
            )
          }
        }
        unsafe { scratch.set_len(2usize) }
        p2_close(file)
        if p2_tag(scratch.as_slice()) != 0u32 {
          ret Result::Err(p2_error(scratch.as_slice()))
        }
        ret Result::Ok(())
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  // A result's words the directory-level calls answer with: the
  // discriminant, then the payload.
  fn p2_status(scratch: &mut Vec<u32>) -> Result<(), OsError> {
    unsafe { scratch.set_len(2usize) }
    if p2_tag(scratch.as_slice()) != 0u32 {
      ret Result::Err(p2_error(scratch.as_slice()))
    }
    ret Result::Ok(())
  }

  // The path relative to the preopened directory it opens through,
  // with the descriptor and the separator's width. The bytes stay the
  // caller's; the calls read them where they are.
  fn p2_at(bytes: &[u8]) -> Result<(i32, *u8, usize), OsError> {
    match p2_resolve(bytes) {
      Result::Ok(spot) => {
        base := unsafe { slice_at(bytes, 0) } as *u8
        rel := unsafe { ptr_offset(base, spot.1 as isize) } as *u8
        ret Result::Ok((spot.0, rel, bytes.len() - spot.1))
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  // The filetype byte the stat record carries, and the kind it names.
  fn kind_of_p2_type(filetype: u8) -> FileKind {
    if filetype == 3u8 {
      ret FileKind::Dir
    }
    if filetype == 6u8 {
      ret FileKind::File
    }
    if filetype == 5u8 {
      ret FileKind::Symlink
    }
    ret FileKind::Other
  }

  // A unix second the runtime reported, or nothing when the platform
  // keeps no such timestamp. Each timestamp writes a tag byte and a
  // seconds word into the stat area, at the offsets the flat record
  // names.
  fn second_of_p2(bytes: *mut u8, tag_at: usize, sec_at: usize) -> Option<u64> {
    tag := unsafe { *(unsafe { ptr_offset(bytes, tag_at as isize) } as *mut u8) }
    if tag != 1u8 {
      ret Option::None
    }
    ret Option::Some(unsafe { *(unsafe { ptr_offset(bytes, sec_at as isize) } as *mut u64) })
  }

  // What the runtime answered about `path`, read through a symbolic
  // link it names. The answer lands in the scratch as the result's
  // flat bytes: the discriminant first, then the record the ok case
  // carries, past the eight the record's own alignment asks for - the
  // type byte, the link count, the size, and each timestamp a tag
  // byte plus a seconds word. A refused call writes its error-code
  // byte where the record would have been.
  pub fn metadata(path: &Path) -> Result<FileMeta, OsError> {
    match p2_at(path.encoded_bytes().as_slice()) {
      Result::Ok(spot) => {
        mut area := Vec::<u64>::with_capacity(11usize)
        unsafe {
          stat_file_at(
            spot.0,
            1u32,
            spot.1,
            spot.2,
            slice_at_mut(area.spare_capacity_mut(), 0) as *mut u64 as *mut u32,
          )
        }
        unsafe { area.set_len(11usize) }
        bytes := unsafe { slice_at_mut(area.as_mut_slice(), 0) } as *mut u8
        tag := unsafe { *(bytes as *mut u8) }
        if tag != 0u8 {
          errno := unsafe { *(unsafe { ptr_offset(bytes, 8isize) } as *mut u8) }
          ret Result::Err(from_errno(errno as u32).or_panic("a failed call reports an error"))
        }
        filetype := unsafe { *(unsafe { ptr_offset(bytes, 8isize) } as *mut u8) }
        size := unsafe { *(unsafe { ptr_offset(bytes, 24isize) } as *mut u64) }
        modified := second_of_p2(bytes, 52, 56)
        accessed := second_of_p2(bytes, 32, 40)
        ret Result::Ok(
          FileMeta {
            kind: kind_of_p2_type(filetype),
            size: size,
            modified: modified,
            accessed: accessed,
          }
        )
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  // Removes the file at `path`. A directory is not a file; the call
  // reports the refusal instead.
  pub fn remove_file(path: &Path) -> Result<(), OsError> {
    match p2_at(path.encoded_bytes().as_slice()) {
      Result::Ok(spot) => {
        mut scratch := Vec::<u32>::with_capacity(2usize)
        unsafe {
          unlink_file_at(
            spot.0,
            spot.1,
            spot.2,
            slice_at_mut(scratch.spare_capacity_mut(), 0) as *mut u32,
          )
        }
        ret p2_status(&mut scratch)
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  // Removes the empty directory at `path`.
  pub fn remove_dir(path: &Path) -> Result<(), OsError> {
    match p2_at(path.encoded_bytes().as_slice()) {
      Result::Ok(spot) => {
        mut scratch := Vec::<u32>::with_capacity(2usize)
        unsafe {
          remove_directory_at(
            spot.0,
            spot.1,
            spot.2,
            slice_at_mut(scratch.spare_capacity_mut(), 0) as *mut u32,
          )
        }
        ret p2_status(&mut scratch)
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  // Moves `from` to `to`, replacing what `to` named: the switch the
  // runtime answers in one step, never as a copy and a delete. The
  // two paths can open through different preopened directories.
  pub fn rename(from: &Path, to: &Path) -> Result<(), OsError> {
    match p2_at(from.encoded_bytes().as_slice()) {
      Result::Ok(old) => {
        match p2_at(to.encoded_bytes().as_slice()) {
          Result::Ok(new) => {
            mut scratch := Vec::<u32>::with_capacity(2usize)
            unsafe {
              rename_at(
                old.0,
                old.1,
                old.2,
                new.0,
                new.1,
                new.2,
                slice_at_mut(scratch.spare_capacity_mut(), 0) as *mut u32,
              )
            }
            ret p2_status(&mut scratch)
          }
          Result::Err(e) => ret Result::Err(e),
        }
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  // Creates the directory `path` names.
  pub fn create_dir(path: &Path) -> Result<(), OsError> {
    match p2_at(path.encoded_bytes().as_slice()) {
      Result::Ok(spot) => {
        mut scratch := Vec::<u32>::with_capacity(2usize)
        unsafe {
          create_directory_at(
            spot.0,
            spot.1,
            spot.2,
            slice_at_mut(scratch.spare_capacity_mut(), 0) as *mut u32,
          )
        }
        ret p2_status(&mut scratch)
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }

  // Cuts the file at `path` down to `size` bytes, or stretches it with
  // zeros up to that length. The file opens for writing and nothing
  // else; a missing file is a refusal, not a creation.
  pub fn set_len(path: &Path, size: u64) -> Result<(), OsError> {
    match p2_open(path.encoded_bytes().as_slice(), 0u32, P2_WRITE) {
      Result::Ok(file) => {
        mut scratch := Vec::<u32>::with_capacity(2usize)
        unsafe {
          set_size(
            file,
            size,
            slice_at_mut(scratch.spare_capacity_mut(), 0) as *mut u32,
          )
        }
        status := p2_status(&mut scratch)
        p2_close(file)
        ret status
      }
      Result::Err(e) => ret Result::Err(e),
    }
  }
}

#[
  when(
    target
      .os !=
      "windows" &&
      target
      .os !=
      "darwin" &&
      target
      .arch !=
      "wasm32" &&
      !(
        target
          .os ==
          "linux" &&
          (target.arch == "x86_64" || target.arch == "riscv64" || target.arch == "aarch64")
      )
  )
] {
  pub fn sync_file(path: &Path) -> Result<(), OsError> {
    _ := path
    panic("file io is not implemented for this target yet")
  }

  pub fn sync_file_data(path: &Path) -> Result<(), OsError> {
    _ := path
    panic("file io is not implemented for this target yet")
  }

  pub fn metadata(path: &Path) -> Result<FileMeta, OsError> {
    _ := path
    panic("file io is not implemented for this target yet")
  }

  pub fn remove_file(path: &Path) -> Result<(), OsError> {
    _ := path
    panic("file io is not implemented for this target yet")
  }

  pub fn remove_dir(path: &Path) -> Result<(), OsError> {
    _ := path
    panic("file io is not implemented for this target yet")
  }

  pub fn rename(from: &Path, to: &Path) -> Result<(), OsError> {
    _ := from
    _ := to
    panic("file io is not implemented for this target yet")
  }

  pub fn create_dir(path: &Path) -> Result<(), OsError> {
    _ := path
    panic("file io is not implemented for this target yet")
  }

  pub fn set_len(path: &Path, size: u64) -> Result<(), OsError> {
    _ := path
    _ := size
    panic("file io is not implemented for this target yet")
  }
}

// What a path named: a file the bytes of which the read counts, a
// directory, a symbolic link, or something else the kernel keeps.
pub enum FileKind {
  File,
  Dir,
  Symlink,
  Other,
}

// What the platform answered about a path: the kind it named, the
// bytes it held, and the moments the platform keeps for it. A
// timestamp the platform does not maintain answers nothing.
pub struct FileMeta {
  kind: FileKind,
  size: u64,
  modified: Option<u64>,
  accessed: Option<u64>,
}

impl FileMeta {
  pub fn kind(self: &Self) -> FileKind {
    ret self.kind
  }

  pub fn is_file(self: &Self) -> bool {
    match self.kind {
      FileKind::File => ret true,
      _ => ret false,
    }
  }

  pub fn is_dir(self: &Self) -> bool {
    match self.kind {
      FileKind::Dir => ret true,
      _ => ret false,
    }
  }

  pub fn is_symlink(self: &Self) -> bool {
    match self.kind {
      FileKind::Symlink => ret true,
      _ => ret false,
    }
  }

  pub fn size(self: &Self) -> u64 {
    ret self.size
  }

  pub fn modified(self: &Self) -> Option<u64> {
    ret self.modified
  }

  pub fn accessed(self: &Self) -> Option<u64> {
    ret self.accessed
  }
}

// Whether the platform holds something at `path`. A path that names
// nothing, or one the caller may not look at, answers false.
pub fn exists(path: &Path) -> bool {
  ret metadata(path).is_ok()
}

// Why a file did not arrive as a string: the read failed, or the
// bytes it held are not well-formed UTF-8.
pub enum ReadStrError {
  Io(OsError),
  InvalidUtf8(Utf8Error),
}

// The whole file at `path` as a string, or the reason it did not
// arrive as one.
pub fn read_file_str(path: &Path) -> Result<String, ReadStrError> {
  match read_file_bytes(path) {
    Result::Ok(bytes) => {
      match String::try_from_slice(bytes.as_slice()) {
        Result::Ok(text) => {
          ret Result::Ok(text)
        }
        Result::Err(e) => {
          ret Result::Err(ReadStrError::InvalidUtf8(e))
        }
      }
    }
    Result::Err(e) => {
      ret Result::Err(ReadStrError::Io(e))
    }
  }
}

// Whether the kind the runtime mapped is the one the caller named.
fn kind_is_not_found(kind: ErrorKind) -> bool {
  match kind {
    ErrorKind::NotFound => ret true,
    _ => ret false,
  }
}

fn assert(ok: bool, what: str) {
  if !ok {
    panic(what)
  }
}

#[test]
fn write_read_back_keeps_bytes() {
  path := Path::from_str("alcy_io_file_test_round_trip.bin")
  data := [0x41u8, 0u8, 0xffu8, 0x42u8]
  match write_file_bytes(&path, data.as_slice()) {
    Result::Ok(_) => {}
    Result::Err(e) => {
      panic(format("the write refused: errno {}", e.code()).as_str())
    }
  }
  match read_file_bytes(&path) {
    Result::Ok(back) => {
      assert(back.len() == 4usize, "the file holds the bytes the write left")
      assert(
        back[0] == 0x41u8 && back[1] == 0u8 && back[2] == 0xffu8 && back[3] == 0x42u8,
        "the bytes come back unchanged",
      )
    }
    Result::Err(e) => {
      panic(format("the read refused: errno {}", e.code()).as_str())
    }
  }
}

#[test]
fn second_write_truncates_file() {
  path := Path::from_str("alcy_io_file_test_truncate.bin")
  first := [104u8, 101u8, 108u8, 108u8, 111u8]
  second := [104u8, 105u8]
  match write_file_bytes(&path, first.as_slice()) {
    Result::Ok(_) => {}
    Result::Err(e) => {
      panic(format("the first write refused: errno {}", e.code()).as_str())
    }
  }
  match write_file_bytes(&path, second.as_slice()) {
    Result::Ok(_) => {}
    Result::Err(e) => {
      panic(format("the rewrite refused: errno {}", e.code()).as_str())
    }
  }
  match read_file_bytes(&path) {
    Result::Ok(back) => {
      assert(back.len() == 2usize, "the file holds the second write alone")
      assert(
        back[0] == 104u8 && back[1] == 105u8,
        "the truncated file holds the rewrite",
      )
    }
    Result::Err(e) => {
      panic(format("the read refused: errno {}", e.code()).as_str())
    }
  }
}

#[test]
fn syncs_accept_written_file() {
  path := Path::from_str("alcy_io_file_test_sync.bin")
  data := [1u8, 2u8, 3u8]
  match write_file_bytes(&path, data.as_slice()) {
    Result::Ok(_) => {}
    Result::Err(e) => {
      panic(format("the write refused: errno {}", e.code()).as_str())
    }
  }
  match sync_file(&path) {
    Result::Ok(_) => {}
    Result::Err(e) => {
      panic(format("the sync refused: errno {}", e.code()).as_str())
    }
  }
  match sync_file_data(&path) {
    Result::Ok(_) => {}
    Result::Err(e) => {
      panic(format("the data sync refused: errno {}", e.code()).as_str())
    }
  }
}

#[test]
fn missing_file_reads_not_found() {
  path := Path::from_str("alcy_io_file_test_missing.bin")
  match read_file_bytes(&path) {
    Result::Ok(_) => panic("a missing file has no bytes to read"),
    Result::Err(e) => {
      assert(
        kind_is_not_found(e.kind()),
        format("a missing file reads as not found: errno {}", e.code()).as_str(),
      )
    }
  }
}

#[test]
fn write_without_directory_refuses() {
  path := Path::from_str("alcy_io_file_test_no_such_dir/x.bin")
  match write_file_bytes(&path, [65u8].as_slice()) {
    Result::Ok(_) => panic("a write beside no directory has nowhere to land"),
    Result::Err(_) => {}
  }
}

#[test]
fn non_utf8_bytes_refuse_str_read() {
  path := Path::from_str("alcy_io_file_test_utf8.bin")
  data := [0x41u8, 0xffu8]
  match write_file_bytes(&path, data.as_slice()) {
    Result::Ok(_) => {}
    Result::Err(e) => {
      panic(format("the write refused: errno {}", e.code()).as_str())
    }
  }
  match read_file_str(&path) {
    Result::Ok(_) => panic("bytes that spell no scalar are not text"),
    Result::Err(ReadStrError::InvalidUtf8(_)) => {}
    Result::Err(ReadStrError::Io(e)) => {
      panic(format("the read refused: errno {}", e.code()).as_str())
    }
  }
}
