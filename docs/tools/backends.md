# Backends and output formats

The compiler carries two backend families. Which one writes a build is a
property of the target, profile, and output kind, not of the source file,
and the answer changes what an artifact looks like. This page collects the
rules and the differences a script or a test has to account for.

## Choosing a backend

`--backend` names a family: `llvm` or `direct`. `--target` names the
machine, including its architecture and OS. The direct family has one
emitter per architecture and picks it from the target. A profile may name
`backend = "auto"`, `"llvm"`, or `"direct"`.

The backend comes from the first of these that names one:

1. `--backend`, which is a strict request: a request this backend cannot
   serve fails with a diagnostic listing the usable backends.
2. The selected profile's `backend`. Built-in `debug` is `auto` and
   built-in `release` is `llvm`; a custom profile defaults to `auto`. A
   named backend that cannot write the target and output kind falls back
   to the first usable backend in automatic order and prints a warning;
   the build still succeeds.
3. Automatic selection.

Automatic selection (`auto`) picks the first usable backend in this
order: a wasm target prefers `direct`; other targets prefer `direct` for
unoptimized requests and `llvm` for optimized ones. Only a backend this
binary carries and that can write the output kind is usable; none is an
error.

| Target, profile, and output | `auto` backend |
| --- | --- |
| Native x86_64/riscv64/aarch64 Linux, unoptimized | `direct` |
| Native x86_64/riscv64/aarch64 Linux, optimized | `llvm` |
| A wasm target, `executable` | `direct` |
| A wasm target, `llvm-ir`/`llvm-bc`/`object` | `llvm` |
| Any other native target | `llvm` |

The wasm targets answer per ABI: `wasm32-wasip1` produces a WASI
preview1 core module, and `wasm32-wasip2` produces a component — the
`wasi:cli@0.2.12` imports the runtime meets are lowered beside the
module's own memory, and the component exports `wasi:cli/run`. A host
that serves the 0.2 series (wasmtime, and anything serving the crates
Rust pins) runs the artifact directly.

`--emit=ir` and `--emit=ir-bc` need no backend at all: they ignore
`--backend` and a profile's `backend` and report the backend as `none`.
The direct emitters write ELF64 objects, so they answer only for Linux
targets; Windows, macOS and other architectures use LLVM. The direct
wasm emitter writes the final module instead.

## What each backend writes

| Output kind | `llvm` | `direct` |
| --- | --- | --- |
| `executable` | object, then the system linker | object, then the system linker on native Linux; final WASI module or component on a wasm target |
| `object` | relocatable object | relocatable ELF64 object on native Linux; - on wasm |
| `asm` | textual assembly | textual assembly on native Linux; rejected on wasm, see below |
| `llvm-ir`, `llvm-bc` | textual IR / bitcode | - |
| `ir`, `ir-bc` | Alcy IR, written by the pipeline | Alcy IR, written by the pipeline |

`--emit=asm` writes one assembly source per target, with a `.s`
suffix. It replaces an unnamed output's suffix like the other modes; it
stops before linking. `-j` does not split an assembly output, the same
as `--emit=llvm-ir`.

The x86 emitters write AT&T syntax by default; `--x86-asm-syntax=intel`
selects Intel syntax. Both spell it: the direct emitter and LLVM's own
printer, which prints its inline asm in the chosen spelling too,
whatever dialect the template was written in. RISC-V and AArch64 have
one assembly spelling and ignore the flag.

## Which implementations a binary carries

GN selects implementations at backend-architecture granularity:

```gn
alcy_backends = [ "all" ]         # all, llvm, direct, or a subset
alcy_llvm_targets = [ "all" ]     # x86_64, riscv64, wasm32, aarch64, arm
alcy_direct_targets = [ "all" ]   # x86_64, riscv64, aarch64, wasm32
```

`all` expands to every implementation the source tree has, so a full
compiler carries them all. The playground sets `alcy_backends` to
`["direct"]` and `alcy_direct_targets` to `["wasm32"]`, which leaves no
LLVM in the wasm binary. A backend's availability is a build-time fact;
its capability for a target and output kind is a separate question, so
a refusal can say whether to use another backend or rebuild with one.

## Consequences of the choice

- **Debug and release can produce different text.** A native unoptimized
  build selects the direct emitter, while an optimized build selects
  LLVM. These write different assembly and different object bytes for
  the same source, just as different optimization levels do. Pin
  `--backend` when the text or bytes have to stay comparable across
  builds; a test that compares generated assembly must name its
  backend. The riscv64 printer emits fixed-width instructions with
  `.option norvc`, so its `.s` assembles to the same instructions as its
  object.
- **Assembly is equivalent, not identical.** The direct x86_64 emitter's
  `.s` assembles to the same program as its object, but not to the same
  bytes. LLVM's own printer includes directives such as `.file` and
  `.prefalign`; those need LLVM's integrated assembler, which `clang -c`
  provides. The direct backend's output targets GNU `as`.
- **The riscv64 and aarch64 emitters link freestanding executables
  through the system linker.** Their program cases are linked without
  a C runtime and run under qemu-user, with `--mode=qemu-riscv64` or
  `--mode=qemu-aarch64` in the case harness. A case that sets
  `libc = true` in `[program]` links the cross C library instead, so
  the dynamic link and the C runtime are exercised there too.
- **wasm has no assembly form.** `--emit=asm` with a wasm target is
  refused with a diagnostic. Use `--emit=executable` for a WASI module.

The implementation of each backend is described in
[the architecture document](../../src/docs/architecture.md).
