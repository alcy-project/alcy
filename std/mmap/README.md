# alcy/std/mmap

Files as memory: a mapping hands the caller the file's bytes where
the kernel put them, for as long as the mapping lives. A mapping is a
borrowed view with an operating-system lifetime, not a descriptor,
which is why the package stands beside `io` rather than inside it.

`Mmap` is a read-only view and `MmapMut` a writable one; both map a
whole file or a range of it, and both unmap when they drop. `MmapMut`
adds `as_mut_slice` for writes and `flush` for the moment the pages
belong to the file rather than to memory.

A range the caller asks for is the contract: the offset is rounded
down to the 64 KiB boundary every supported kernel maps on (the common
multiple of the 4 KiB, 16 KiB, and 64 KiB pages Linux runs with and of
the granularity Windows maps at), the length is clamped to the bytes
the file actually holds past the offset, and an offset at or past the
end maps nothing at all. What the caller sees is the bytes they named,
whatever the kernel had to map to get there.

A mapping is safe to hold while the file keeps its size: the kernel
refuses nothing another process does to the file, and a mapping whose
file shrinks underneath it faults on the pages the shrink took away.
The language cannot guard an outside hand, so the caller owns that
promise the way it owns any pointer that outlives what it points at.

- Linux maps through the calls `arch::syscall` carries; the file's
  own descriptor is closed once the pages are mapped.
- Darwin maps through the C library, the only surface the system
  sanctions (`mmap`, `munmap`, `msync`); the descriptor is closed once
  the pages are mapped, the way the Linux mapping's is, and the flush
  waits with the system's own `MS_SYNC`.
- Windows maps through the calls kernel32 exports (`CreateFileW`,
  `CreateFileMappingW`, `MapViewOfFile`), declared as a foreign
  interface and resolved by the link.
- A target with neither mapping surface — wasip1, for one — refuses
  `map` with the panic every unimplemented target raises, the way
  `io`'s own file calls do.
