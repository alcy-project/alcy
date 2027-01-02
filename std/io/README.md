# alcy/std/io

Reading and writing whole files, the standard streams, and the
sync that makes written bytes durable. A mapping lives beside this
package in `alcy/std/mmap`, which hands the caller the file's bytes
where the kernel put them.

## The two levels a write answers

A write answers when the bytes left this process. On every target the
kernel keeps written bytes in a cache shared by the whole machine, so
another process reading the file sees them from then on; nothing a
crash of this process takes away is lost. What a write does not answer
is the machine losing power: the bytes are in the kernel's hands, not
the device's.

A sync answers that. `io::file::sync_file` returns when the file's
dirty pages are on the device, so the bytes survive the power going
away. `io::file::sync_file_data` answers the same for the data and
lets the metadata a read does not need — timestamps, mostly — wait
for the kernel's own schedule. Windows draws no such line:
`FlushFileBuffers` carries the data and the metadata alike, so both
calls answer to the same strength there and neither is weaker than a
`fdatasync` would be.

A sync opens the file for writing — making bytes durable is a
writer's claim — and takes the errors the open and the sync report
through `OsError`.

`MmapMut::flush` answers at the second level too: the mapped pages go
to the file, and the file's buffers to the device, before it returns.

## What a write does not promise

`write_file_bytes` truncates the file it writes and is not atomic: a
process that dies part-way leaves the bytes it managed to put in the
page cache, and nothing more. A caller that needs the old contents or
the new ones, never a mixture, writes to a fresh name and renames —
a surface this package does not carry yet.

A file created and synced is durable in its contents. The *name* it
was created under is a directory entry, and lives in the directory:
making a fresh name survive power loss takes a sync of the directory
itself, which this package does not carry yet.

## The moves the directory answers

Beside the whole-file reads and writes the package carries the
directory-level surface: `create_dir`, `remove_file`, `remove_dir`,
and `rename`, plus the questions a caller asks before and after them
— `exists`, `metadata`, and `set_len`, which cuts an existing file
down or stretches it with zeros. `rename` answers in one step the
kernel performs: a caller that needs the old contents or the new
ones, never a mixture, writes to a fresh name and renames.

`metadata` answers the kind the path names (`FileKind`: a file, a
directory, a symbolic link, or something else), the bytes it holds,
and the timestamps the platform keeps — a moment it does not
maintain answers nothing. The read goes through the symbolic link the
path names, the way an open would.

A directory removal takes an empty one: entries left inside answer
the kernel's own refusal. A removal of nothing is a refusal too, and
`exists` answers false there rather than raising.

## The standard streams

`print` and its forms write through to the kernel as they format: no
user-side buffer holds the bytes back, so there is nothing to flush
and a crash loses only what a crash of the process would lose
anyway. `sys::raw::write` answers the counts, and the interrupted
call retries inside the print machinery.

## What each target carries

Linux on x86_64, riscv64, and aarch64 answers the file calls, the
syncs, and the directory-level surface through the `arch` package's
syscall wrappers — the `*at` forms and `statx`, whose wider answer
the buffer grants room for in full. Darwin answers them through the C
library, the only surface the system sanctions; it draws no line a
fdatasync would read, so both syncs are `fsync` there, and the move
is the `renameat` form. Windows answers them through kernel32,
declared as a foreign interface the link resolves: the reads and
writes through `ReadFile` and `WriteFile`, the syncs through
`FlushFileBuffers`, which carries the data and the metadata alike so
`sync_file_data` draws no weaker line there, and the directory work
through `DeleteFileW`, `RemoveDirectoryW`, `MoveFileExW`, and
`CreateDirectoryW`, with `GetFileAttributesExW` answering what a path
names. WASI answers them through the calls the runtime carries:
preview1's through the preopened directory whose name prefixes the
path — the one the runner mounted — with `path_unlink_file`,
`path_remove_directory`, `path_rename`, `path_create_directory`, and
the filestat pair beside the opens; and preview2's through `open-at`
on the same directories, streams for the bytes, the descriptor's
syncs for the line, and the descriptor's own `create-directory-at`,
`set-size`, `stat-at`, `rename-at`, `unlink-file-at`, and
`remove-directory-at` for the rest. There the two syncs are their own
calls, drawn in full.
Every other target reports the gap with the panic the unimplemented
surfaces raise, and a mapping names no concept at all where no
mapping call exists (`alcy/std/mmap`).
