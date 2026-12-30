# FFI, Unsafe, and Platform Boundaries

The `unsafe` opt-in, `extern "C"` declarations, and the freestanding
link mode are Bootstrap, described here as they work today. The rest
of the chapter is reserved: it is kept so the design does not
foreclose the baremetal story.

## Unsafe (Bootstrap)

- The opt-in is `unsafe fn` and `unsafe { ... }` blocks, and it is
  lexical: an operation it covers may appear only inside such a
  block, and an `unsafe fn` body is not one implicitly, so a reader
  sees which act is unsafe rather than merely that the function is.
- `unsafe { ... }` is an expression whose value is the block's, and
  everything inside is checked as it was outside: the opt-in changes
  what is allowed, never what is inferred, borrowed, or moved.
- A call to an unsafe function is an operation the opt-in covers. An
  unsafe function that becomes a value waits for unsafe function
  types, so using one in value position is refused rather than
  handing safe code a call with no opt-in on it.
- Dereferencing a raw pointer is an operation the opt-in covers, for a
  read and for a write. Writing needs a `*mut` pointer and a `mut`
  binding that names it, the same way writing through a reference
  needs a `&mut` and a `mut` binding.
- Offsetting a raw pointer is an operation the opt-in covers. It is a
  call to `ptr_offset`/`ptr_offset_mut` (`items.md`), not a rule of
  `*`, so the opt-in sits on the call.
- The precondition-carrying intrinsics are declared `unsafe` —
  `memcopy_bytes`, `str_from_parts`, `slice_from_parts`,
  `slice_from_parts_mut`, `alloc`, `dealloc`, `elem_ptr`, `elem_ref`,
  `uninit_assume`, `ptr_offset`, and `ptr_offset_mut` — and the
  checker verifies the marker against the canonical set the way it
  verifies the shape (`items.md`), so the declaration and the opt-in
  cannot drift. `uninit_write` and `uninit_ref` stay safe: they are
  the safe half of `MaybeUninit`. Byte access, `size_of`, `align_of`,
  `print`, `println`, `panic`, and `sys_write` stay safe too.
- Safe code MUST NOT be able to cause undefined behavior; that
  guarantee stays load bearing. Unsafe code carries the obligations
  the compiler cannot check: a dereference names a live, aligned,
  initialized object; `&mut` exclusivity holds through raw pointers
  as through references; an `extern "C"` call satisfies the callee's
  C contract; `uninit_assume` reads storage that was written. A safe
  abstraction built over unsafe operations is where those
  obligations are established.
- Unsafe receiver and spec methods are not implemented yet: the
  marker parses and is refused where it appears.

In one place, what the opt-in covers and what it leaves intact:

| | |
| --- | --- |
| Allows, only inside the opt-in | dereferencing a raw pointer, for a read and for a write; offsetting one, as a `ptr_offset`/`ptr_offset_mut` call; calling an `unsafe fn`; calling an `extern "C"` function or a value of C function pointer type; calling a precondition-carrying intrinsic; an `asm(...)` block |
| Leaves unchanged | everything else is checked as it was outside: inference, borrowing (exclusivity, the shared read-only promise), the move rules, and regions. An `unsafe fn` body is not an unsafe block implicitly |
| The caller must keep | a dereference names a live, aligned, initialized object; `&mut` exclusivity holds through raw pointers as through references, and a reference built from one accepts the reference's promise; an `extern "C"` call satisfies the callee's C contract; `uninit_assume` reads storage that was written |

## Raw pointers (Bootstrap)

- `*T` and `*mut T` are thin, Copy, and outside the region system: a
  value that carries one carries no loan, and a loan the cast was
  taken through expires at the cast. They are the address without
  the obligation.
- Creating one is safe: `&x as *T`, `&mut x as *mut T`, `p as *mut
  U`, and `&x as usize` all move the address around without reading
  through it. `*mut T` coerces to `*T` the way `&mut T` coerces to
  `&T`, and `as` crosses raw pointer kinds, pointees, and integers in
  both directions, which is what makes `0 as *T` the null pointer.
  `&T` never casts to a `*mut T`, and a raw pointer never casts back
  to a reference: a tracked reference has to be built where its loan
  comes from.
- Dereferencing and offsetting are operations the opt-in covers. A
  `*mut T` names a writable place; a `*T` reads only, and a write
  through one is rejected before the opt-in is consulted.
- Two raw pointers of one type compare with `==` and `!=` by
  address; ordering is not defined. An erased `void*` will spell as
  `*u8` and cast until it earns its own spelling.

## External functions (Bootstrap)

- `extern "C" { ... }` declares bodyless functions, and each
  declared name is the symbol the linker resolves: an extern
  declaration is not mangled. `"C"` is the only convention accepted;
  another string is a diagnostic. The block is one item for
  visibility, so `pub extern "C"` exports every declaration in it.
- Calling a declared function is an operation the opt-in covers, so
  the call names `unsafe { ... }`. There is no `unsafe extern`
  spelling.
- The ABI is scalars, raw pointers, and `()` as a return. A
  `char` maps to an unsigned byte and a `rune` to a 32-bit word.
  Everything else is refused with a diagnostic: by-value aggregates,
  `str`/slices/references, closures, and variadics. The one function
  shape that crosses is the C function pointer described below.
  The callee's own contract is the caller's `unsafe` block to keep.
- `extern "C" fn name(...) { ... }` defines a function with the C
  ABI. The body is checked like any other body, so calling one from
  alcy code is an ordinary call and needs no opt-in; the C ABI it
  carries is for callers outside the language. A non-generic
  definition exports its symbol under the written name, so a C caller
  can link it; a generic definition exports a mangled instantiation
  and is used from alcy code only. The parameters and the return type
  obey the same ABI slice as a declaration, so nothing a definition
  can spell reaches across that a declaration could not.
- `extern "C" fn(A, B) -> R` is the type of a pointer to a C function:
  a single word holding a code address. It is a first-class value
  type — it may flow through locals, parameters, returns, and
  struct fields — and calls through it use the C ABI with no
  environment. Calling through one is an operation the opt-in covers,
  for the same reason calling a declaration is: the pointer is where
  the callee's contract starts, and the compiler cannot see across it.
  A value of the type can be produced only by an
  `extern "C" fn` definition or instantiation; a closure pair, an
  owning function type `fn(A) -> R`, or a view `(A) -> R` is a
  different type and does not convert, because the two carry
  different words. An unsafe function used as a value stays refused,
  as everywhere else in value position.
- A named `extern "C" fn` used as a value produces the pointer.
  A generic `extern "C" fn` does so with explicit type arguments —
  `name::<T, U>` in value position — and the instantiated body is
  what the pointer names. A generic alcy `fn` used as a value is
  refused: it is not a C function, and a closure value is what the
  alcy closure convention can name. Conversion between the two
  conventions is refused rather than guessed.
- The staged `ffi` package supplies `CStr` and `CString` for the bytes
  an extern declaration reads through a pointer. Their termination,
  borrowing, and UTF-8 decoding contracts are in `types.md`.

### Externals on WebAssembly (Bootstrap)

- On `wasm32-wasip1`, an extern "C" declaration the runtime does not
  answer itself is emitted as an import from `wasi_snapshot_preview1`
  under the declared name. `fd_write`, `fd_read`, and `proc_exit`
  name the imports the runtime itself already uses, so an extern that
  declares one of those three reuses the runtime's slot instead of
  growing a second import of the same function. The same reuse holds
  for the runtime's own slots on every target, when the declared
  signature is the slot's signature; a declaration that names a
  runtime slot with a different signature is rejected rather than
  bound to an import whose type does not match the operands.
- The import's signature is the extern's signature. Scalars and raw
  pointers map one word per value; zero-sized parameters carry no
  word. Aggregates, `str`, slices, references, and functions do not
  cross, and a declaration whose shape cannot lower to a preview1
  signature is reported rather than emitted as a wrong import.
- On `wasm32-wasip2`, extern "C" declarations that are not the
  runtime's own are not supported; the component-model ABI an import
  there would need is a separate, later step. Unknown externs there
  are rejected.
- The standard library declares `fd_write`/`fd_read` under
  `target.env == "p1"` and calls WASI directly; on every other target,
  `sys_write`/`sys_read` remain the intrinsic the compiler provides.
  File and argument access on wasip1 stays unimplemented.

## Inline asm (Bootstrap)

- `asm("template", operands...)` is an expression whose value is the
  value the template leaves in the output register; it only appears
  inside an `unsafe` block. The template is a string of target
  instructions, one per line; `#` starts a comment and blank lines are
  ignored. A template names a straight-line sequence: a branch, a
  label, `call`, `ret`, or a directive is a diagnostic, as is a target
  the backend does not know how to assemble.
- The first line of the operand list is the template; a comma after it
  is optional, so `asm("nop")` needs none. The operand list is
  comma-separated with an optional trailing comma; newlines are not
  allowed inside it unless a comma came first.
- An operand is `in("reg") expr` (a value the template reads), `out("reg")`
  (a register the template writes, no input), or `inout("reg") expr`
  (a value read into the register and written back out). `in` is the
  loop keyword reused in this position; `out`, `inout` and `clobber` are
  contextual keywords of this expression. At most one operand names an
  output (one `out` or one `inout`); more is a diagnostic. The value of
  the expression is that output: the register's width as a signed
  integer for `out` (the widest the register holds), or the input
  operand's type for `inout`. With no output the expression's value
  is `()`.
- Registers are named by arch-specific spellings: the x86-64 GPRs
  `rax` … `r15`, the riscv64 GPRs `zero`, `ra`, `sp`, `gp`, `tp`, `t0`–`t6`,
  `s0`–`s11`, `a0`–`a7`, and the `x0`–`x31` aliases, and the aarch64 GPRs
  `sp` and `x0`–`x30`. A register the target does not have is a diagnostic;
  a register the program's syntax reserves for the frame (`rsp` and `rbp` on
  x86-64, `sp`/`x2` and `s1`/`x9` on riscv64, `sp`/`x31` and `x29` on
  aarch64) is rejected, as is a register the entry wrapper pins for the
  argument vector (`tp`/`x4` for argv, `s5`/`x21` for argc on riscv64;
  `x21` and `x22` for argc and argv, and `x28` for the indirect-result
  pointer, on aarch64; x86-64 keeps them in memory), even where it is
  spelled differently on the other target. Every register named in an
  operand or a `clobber` list may be named once across the whole list.
- `clobber("reg", ...)` names registers the template may write beyond
  its output. `clobber("memory")` is the memory clobber: the template
  may read or write memory the compiler cannot see, which is the
  ordinary way to keep memory accesses on both sides of the asm in
  order. Without it the compiler is free to move memory accesses
  across the block.
- The operands are ordinary expressions: they are evaluated before the
  template runs, and the `inout` operand's slot is where the result
  comes back. The template sees the registers, the compiler sees the
  operand expressions, and neither sees the other's machinery. The
  compiler moves values into and out of the named registers around the
  template, and the register allocator treats the named registers and
  the clobbers as busy for the template's duration.
- The target of the host instruction set decides what the template
  means; Alcy does not interpret it. The LLVM backend hands the text
  to LLVM's inline assembler, which knows the host target's encoding.
  The direct backend
  assembles a whitelist of instructions (`syscall` and `nop` on
  x86-64, `ecall` and `nop` on riscv64, `svc` and `nop` on aarch64) and
  refuses anything else with a diagnostic that names the offending line.
  `wasm32` is refused outright with a diagnostic naming the target.
- The ABI the compiler applies around the block is the ordinary one:
  the frame is intact, the stack pointer is unchanged by the template,
  and a register the template does not name and is not declared in
  `clobber` keeps its value. The template must be straight-line, must
  not change the stack pointer, and must not touch the frame register;
  breaking any of these is undefined behavior with no diagnostic.
- The block is not a general escape hatch: it cannot name a label,
  jump anywhere, or change control flow, and it cannot carry a value
  wider than a single machine word. A pointer may be passed, but the
  compiler keeps no provenance for it across the block — passing a
  pointer to `unsafe` code that keeps it alive past the block is the
  block's own contract, like any other `unsafe` operation.

## Freestanding (Bootstrap)

- The default executable link runs in-process with the linker the
  compiler carries, on Linux, macOS, and Windows; a `linker` in
  `.alcy/toolchain.toml` or `--linker` on the command line replaces
  it, and an install whose build embedded no linker falls back to
  spawning a driver from PATH. A build targeting another machine
  needs a configured driver: the embedded linker links what the host
  can run, and nothing else.
- A hosted build for a Linux target links the system C runtime by
  default: the C runtime's startup enters `main`, which keeps its
  signature, and an `i32` main is the process status, `()` is zero,
  and an enum main writes `main returned Err` to stderr and exits 1
  on a variant other than the first. A hosted build goes through the
  C runtime's startup objects, so a sanitizer runtime can join it;
  a freestanding one cannot, which is the reason `--sanitize` runs
  against a hosted build through a compiler-style driver - the
  embedded linker names crt and libc and nothing else. The embedded
  linker links this default too, probing the host's usual startup
  files and loader once per process. `.alcy/toolchain.toml` with
  `freestanding = true` asks for the kernel-only link instead: no
  startup objects, no dynamic linker, and no libc. On that link the
  kernel enters `_start`, which reads `argc` and `argv` off the
  initial stack into the registers the program's `main` expects and
  calls it; the program ends through the exit syscall, with the
  same rules for the exit code.
- A hosted build for a macOS target links the SDK's C runtime
  startup object and `libSystem`, and nothing else. libSystem is the
  one sanctioned C library on Apple platforms: no glibc or musl, no
  libc++, and no other library. The startup is the SDK's
  `usr/lib/crt1.o` and the library is the SDK's `usr/lib/libSystem.tbd`;
  both are discovered from `SDKROOT`, then `DEVELOPER_DIR` (an Xcode
  Developer directory, or any root with an `SDKs` directory), then the
  usual SDK locations (Command Line Tools, then Xcode), highest
  version first. The link fixes the deployment floor to macOS 11.0,
  which arm64 requires and which bounds the load commands and the
  symbol variants `libSystem.tbd` carries. A host with no SDK falls
  back to the spawned driver; a trace session names the link
  `lld-link` when the embedded linker ran, so the two paths are
  distinguishable in a log.
- A hosted build for a Windows target links `kernel32.dll` and
  nothing else: no startup objects, no C runtime, no UCRT. The entry
  point is `_start`, which the loader enters with no arguments; it
  gathers them from `GetCommandLineW`, parsed the way a command line
  is documented to parse, before the program starts. The kernel is the
  allocator (`VirtualAlloc`), the standard handles are the descriptors,
  and the exit is `ExitProcess`, so an `i32` main is the process
  status and an enum main behaves as it does everywhere else. The link
  needs only the kernel import library: it is discovered from
  `WindowsSdkDir` and `WindowsSDKVersion`, then the newest `10.0.*`
  kit under `Windows Kits\10\Lib`, and a host with no SDK falls back
  to the spawned driver.
- `.alcy/toolchain.toml` with `freestanding = true` asks for the
  kernel-only link. On Linux the hosted default links the system C
  runtime, so the flag is how a Linux build asks for it; the entry
  is `_start` exactly as above, with the same rules, on a package
  that opted in. A program that writes its own
  `#[mangle(never)] fn _start` takes the kernel's entry itself: the
  compiler synthesizes no wrapper of that name, gathers no `argc`
  and `argv`, and the program needs no `main` — everything the
  kernel hands the image is the program's to read, and everything it
  must do (the exit syscall among them) is the program's to spell.
  The signature a user `_start` may take is no parameters and a
  return of `!`, `()`, or `i32`. A Windows target has
  no separate freestanding mode: the kernel-only link is what a
  hosted build is. A macOS target has no freestanding mode either:
  libSystem is the only sanctioned route to the kernel there, so
  `freestanding = true` is refused with a diagnostic naming the
  target rather than linking a kernel-only program the runtime
  cannot serve.
- A runtime piece is defined only when the program declares it, so a
  program carries only what it uses. The pieces reach the kernel
  through raw syscalls: `print`, `println`, and `panic`
  write with the write syscall, `panic` then exits nonzero, and
  `alloc`/`dealloc` map and unmap anonymous memory, so the heap
  containers work without a C allocator. The sequences are written
  for x86-64, aarch64, and riscv64.

## Layout and statics

- Default struct layout is compiler-chosen. `#[repr(C)]` on a `struct`
  item fixes the struct's layout to the platform's C layout: fields in
  declaration order, each at the next offset its own alignment allows,
  with tail padding to the struct's own alignment, and nothing else.
  The default layout Alcy gives structs already satisfies the rule;
  the attribute is a contract with FFI, not a different layout, so the
  shape stays put whatever the compiler-chosen default becomes, and a
  C declaration and the Alcy `struct` it names keep sharing offsets
  across compiler versions and platforms (subject to each field's own
  C alignment on the target). The attribute applies to structs only
  and refuses a struct with no fields, mirroring C, which has no empty
  struct. `#[when]`, the item gate on the platform axis, poses no
  interaction with `repr(C)`: both may appear, one is a build decision
  and the other a shape. C fixed-width integer types are intended to be
  bit-compatible with Alcy integer types.
- `static` items MUST NOT contain `&mut`. Shared references to static
  storage are permitted. Mutable statics do not exist, and adding
  them needs careful review.

## Mangling

- Alcy-convention symbols are mangled per signature and start `_A`;
  `extern "C"` names are unmangled (see `modules.md`). A length is a
  maximal digit run naming the bytes that follow it, and the rule is
  unambiguous because everything a length prefixes is an identifier
  the lexer's own rule spelled: never empty and never opening with a
  digit (a count is always followed by a type tag or the end of the
  symbol). An empty module path is zero segments.
  The compiler's own runtime entries (the panic handler, the
  allocator, the syscall shim, the process accessors, the backtrace
  tables) carry the same `_A` scheme with the kind byte `r`: `_A1r`,
  then the module path's segments (zero for the root), then `.`, then
  the item's length and name. It
  carries no type information. No source item can produce that kind,
  so a runtime symbol can never masquerade as one; `demangle` reports
  it as a runtime symbol carrying the item's path and name (for
  example, `_A1r3sys.5write` decodes to the item `sys::write`), and
  `runtime_symbol` spells one from an item. These symbols are an
  implementation detail of the compiler and may change between
  compiler versions; source never declares them.
