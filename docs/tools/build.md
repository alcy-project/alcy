# `alcy build`

Build the package or project in the current directory (or the one you
name).
`alcy build` is the verb you run after `alcy check` says the source
is correct and you want to run it; it produces the artifact, writes
it beside the manifest, and tells you where it went.

## Usage

```console
$ alcy build [--release | --profile <NAME>] [--emit MODE]
             [--x86-asm-syntax att|intel] [--backend NAME] [--target TRIPLE]...
             [--all-targets] [--output PATH] [--linker DRIVER]
             [--link-args ARG]... [--no-cache] [--freestanding] [DIR]...
```

Each `DIR` names a package or a project (default: the current
directory). A positional that ends in `.al` is rejected - use
`alcy compile` for a single file.

## What it reads

`alcy build` reads the nearest `alcy.toml` under the argument
(including the argument). Its `[[bin]]` and `[lib]` entries are what
get built; `[dependencies]` are resolved closed to the package. A
project (`alcy.toml` with a `[project]` table naming members) builds
every listed member.

For a package with several targets, everything is built. Several
directories may be named; each is built in turn and the receipt counts
every root and target the run produced.

## Output placement

Unless you name one, the artifact lands under the directory named after
the target triple it was built for, in the `out/` the scaffold's
`.gitignore` ignores:

| Case | Artifact location |
| --- | --- |
| Package with one `[[bin]]` | `<package>/out/<triple>/<name>` |
| Package with `[lib]` | `<package>/out/<triple>/<name>.o` |
| Project | `<project>/out/<triple>/<member>/<name>` per member |

The triple is the one the build resolved: a `--target host` build
writes under the host's real triple, never the word `host`. The build
cache stays in the shared `out/.cache`; its entries key on the triple,
so the targets never meet inside it.

`--output` names one artifact, so it is rejected for a project and
rejected for a package with more than one target. A run that selects
several targets - repeated `--target`, or `--all-targets` - is such a
run, and `--output` is refused beside either. `-o -` means stop
and fail like any other invalid value - the compiler never streams an
artifact it cannot verify.

## Targets

`build` reads the same target selection `alcy check` does:

| Flag | Meaning |
| --- | --- |
| `--target <triple>` | Build for the given target instead of the host. Repeatable; each triple is built in turn. |
| `--all-targets` | Build every target the package declares in `[package] targets`, or, if none, the toolchain's default set. |
| `--target` with `--all-targets` | Built in addition to the set `--all-targets` selects; the named targets are built first. |
| `--allow-unsupported-targets` | Downgrade the "dependency does not declare support" error to a warning and still run the build. See [targets.md](../spec/targets.md) for the contract. |

The run opens with a `Building` line naming the package, project, or
file - with the target count when there are several - and closes each
configuration with a line naming its triple and its time, `FAILED`
appended when it failed, followed by its own diagnostics. With several
configurations the run builds every one of them, in the order the
manifest (or the command line) names them, even when one fails, and one
`Summary` line closes the run and names the targets that failed. With
one configuration the same lines print, without the target count on
the first. Exit code is 3 if any configuration failed to build, else 0.

`--output` names one artifact, so it is refused when a run selects
several targets or several roots.

## Flags

### Profile

| Flag | Values | Default | Meaning |
| --- | --- | --- | --- |
| `--release` | flag | off | The built-in `release` profile. The same as `--profile release` |
| `--profile` | name | `debug` | A profile by name: built-in `debug`/`release`, or one `.alcy/profile.toml` declares |
| `--on-panic` | `abort`, `backtrace` | `abort` | What a panic does before the process ends; overrides the profile's `on-panic` |
| `--optimize` | `on`, `off` | on | Run the optimizer: `on` selects `o2`, `off` selects `o0`. The coarse spelling of `--opt-level`; give one or the other |
| `--opt-level` | `o0`, `o1`, `o2`, `o3`, `os`, `oz` | (profile) | The optimization level; overrides the profile's `opt-level` |
| `--debug-info` | `off`, `line`, `full` | (profile) | How much debug information the output carries; overrides the profile's `debug-info` |
| `--overflow-checks` | `on`, `off` | on | Abort on integer overflow; overrides the profile's `overflow-checks` |
| `--asserts` | `on`, `off` | on | Whether `debug_assert` expands to a check; overrides the profile's `asserts` |
| `--sanitize` | `address`, `undefined` | off | `address` instruments memory with the LLVM backend and a compiler-style link driver, which links the runtime; `undefined` traps on null or misaligned raw-pointer dereferences and corrupt plain enum tags on both native backends, with no runtime |
| `--split-dwarf` | flag | off | Write split DWARF: a skeleton CU in the object and the full debug info in a `.dwo` beside the artifact; needs the LLVM backend and `debug-info = "full"` |
| `--opt NAME=on\|off` | name | (profile) | Override one optimizer feature. Repeatable; a later occurrence wins. |
| `--list-optimizations` | flag | off | List the optimizer feature names and their defaults, then exit. |

`--release` and `--profile` may not be given together.

### Output

| Flag | Values | Default | Meaning |
| --- | --- | --- | --- |
| `-o`, `--output` | path | (per table above) | Literal output path |
| `--emit` | `executable`, `object`, `asm`, `llvm-ir`, `llvm-bc`, `ir`, `ir-bc` | `executable` | What to write. An unnamed file replaces the suffix: `foo.al` -> `foo.o`, `foo.s`, `foo.ir`, `foo.bc`, `foo.ll`, `foo.irb`; the executable keeps its platform's suffix (none on POSIX, `.exe` on Windows; `.wasm` for a wasm target) |
| `--x86-asm-syntax` | `att`, `intel` | `att` | The spelling an x86 `--emit=asm` output writes. Every other target prints its own assembly and ignores it |
| `--backend` | `llvm`, `direct` | the profile's `backend` (`auto` for debug, `llvm` for release) | Which backend writes the code. A request this backend cannot serve fails; the profile's backend falls back with a warning instead. `--emit=ir`/`--emit=ir-bc` need no backend at all and ignore the flag. See [Backends and output formats](backends.md) |
| `--target` | `<triple>` | `host` | The machine to build for (`wasm32-unknown-emscripten` is a real target). Repeatable; see [Targets](#targets) above |
| `--manifest` | `<file>` | (root's alcy.toml) | Read the goal package's manifest from this file. The root does not move: module paths, dependency paths, and project member paths in it resolve against the root, and `.alcy/` is still looked up beside it |
| `--no-cache` | flag | off | Neither read nor write the build cache for this invocation |
| `--allow-unsupported-targets` | flag | off | Warn instead of failing when this package or a dependency does not declare the target being built |

`--emit=asm` writes one assembly source per target and stops before
linking. The text depends on the backend the profile selects, so pin
`--backend` when it has to stay comparable; the details are in
[Backends and output formats](backends.md).

### Linking

| Flag | Values | Default | Meaning |
| --- | --- | --- | --- |
| `--linker` | driver | (default) | System linker driver for executable builds; overrides `.alcy/toolchain.toml` |
| `--link-args` | argument | (empty) | Argument for the link driver after the objects. Repeatable, one element each; overrides `.alcy/toolchain.toml` |
| `--freestanding` | flag | off | Link without the C runtime and enter at `_start`; overrides `.alcy/toolchain.toml` |

The default is an in-process link with the lld the compiler carries,
on Linux, macOS, and Windows; it falls back to a `clang` from PATH when
the platform's inputs are not found. Linux hosted links the system C
runtime: the C runtime's startup enters `main`, and the embedded
linker probes the host's usual startup files and loader once per
process; `freestanding = true` asks for the kernel-only link instead.
macOS links the SDK's
`usr/lib/crt1.o` and `libSystem` from the SDK named by `SDKROOT`, or
by `DEVELOPER_DIR`, or the newest Command Line Tools or Xcode SDK;
the deployment floor is 11.0. `--timings` names the link
`lld-link` when the embedded linker ran; a log with no `lld-link`
row means the spawned driver did the work instead.
Windows links `kernel32.dll` and
nothing else: the import library is found from `WindowsSdkDir` and
`WindowsSDKVersion`, or the newest `10.0.*` kit under
`Windows Kits\10\Lib` (vcvars puts both in the environment). An
install whose build embedded no linker behaves as it did before: the
default is a `clang` from PATH. A build targeting another machine
needs a configured driver either way.

### `.alcy/toolchain.toml`

```toml
linker = "ld.lld"
link-args = ["-znow"]
freestanding = true
```

`freestanding = true` links without the C runtime: no startup files,
no libc, and the compiler emits `_start` as the entry instead of
`main`. A freestanding build's `main` keeps its signature and its
value becomes the process's exit code. On Linux the hosted default
links the system C runtime, so the flag is how a Linux build asks
for the kernel-only link.
A `--freestanding` flag replaces this key for one invocation; the
file's value stands when the flag is absent.
A macOS target has no freestanding mode: libSystem is the only
sanctioned route there, so the flag is refused with a diagnostic
naming the target.

A Windows hosted build links `kernel32.dll` and nothing else: no
startup objects, no C runtime, no UCRT. The compiler emits `_start` as
the entry; it gathers the process arguments from `GetCommandLineW`
before the program starts, and the process ends through `ExitProcess`.
`alcy-test`, `alcy build` and `alcy run` all get the same link; no
flag selects it. A non-Windows host cannot link a Windows target by
itself: `--target x86_64-pc-windows-msvc` there needs `linker` and
`link-args` naming a Windows linker and the library paths in the
package's `.alcy/toolchain.toml`. The Windows linker is `lld-link`,
which ships with lld; an ELF linker such as `ld.lld` cannot write the
PE/COFF image a Windows build links, whatever flags it is handed.

### The profile file

```toml
[debug]
on-panic = "backtrace"
overflow-checks = true
debug-info = "full"

[release]
on-panic = "abort"
opt-level = "o3"

[fast]
opt-level = "o2"
overflow-checks = false
```

Known keys are `on-panic` (`abort` or `backtrace`), `opt-level`
(`o0`, `o1`, `o2`, `o3`, `os`, or `oz`), `debug-info` (`off`, `line`,
or `full`), `overflow-checks`, `asserts`, `backend` (`auto`, `llvm`, or
`direct`: `auto` picks the backend for the target, output kind, and
optimization setting without warning; a named backend is a request, and
when it cannot serve the build the compiler falls back to another backend
and prints a warning; `--backend` overrides the profile's backend and
fails rather than falling back), and `opt`, and the value grammar for
booleans is the TOML-native `true`/`false`. A `[<profile>.opt]` table
overrides individual optimizer features, named as `--opt` spells them; an
unknown key anywhere in the file is an error. A declared `[fast]` is what
`alcy build --profile fast`
selects. A package may override the built-in keys in the built-in tables; a
table of its own may use them with their own values, or derive ones it names
from defaults.

## Where LLVM lives

A local build downloads the pinned fork artifact once and keeps it in
the OS cache, under `~/.cache/alcy/llvm` on Linux,
`~/Library/Caches/alcy/llvm` on macOS, and `%LOCALAPPDATA%\alcy\llvm`
on Windows (`XDG_CACHE_HOME` overrides the first). The cache key is the
repo's `llvm_fork_tag`, the host triple, and debug/release, so branches
that pin different LLVM builds never share an install. Deleting the
cache is safe; the next build downloads it again.

`--no-llvm-cache` or `ALCY_LLVM_CACHE=0` keeps the old per-worktree
install under `out/third_party/llvm` instead. An explicit `--llvm-dir`
always wins over the shared cache.

## Examples

```console
$ alcy build
Building  package hello (1 target)
Summary   1 package built  (debug profile, 4.3 KiB, 28.6 ms, 96.9 MiB peak, cache miss)

$ alcy build --json
{"version":2,"command":"build","status":"ok","outcome":"built","cache":"miss","configuration":{"target":"host","backend":"direct","output_kind":"executable","profile":"debug","linker":null,"output":null},"summary":"Summary   1 package built  (debug profile, 4.3 KiB, 23.4 ms, 96.6 MiB peak, cache miss)","output_path":"out/x86_64-unknown-linux-gnu/hello","subject":"1 package built","stats":{"files":0,"modules":0,"functions":120,"findings":0,"fixes":0,"tests":0,"test_failures":0,"test_ended_early":false,"output_bytes":4416,"wall_ns":23438168,"peak_memory_bytes":101269504},"diagnostics":[]}

$ ls out/x86_64-unknown-linux-gnu/
hello
```

With several configurations the JSON document carries a
`configurations` array instead of the single-run fields: one element
per built target, each with `target`, `status`, `outcome`, `cache`,
`output_path`, `stats` (`files`, `modules`, `functions`,
`output_bytes`) and its own `diagnostics`. The top-level `diagnostics`
is not emitted in that mode, and there is no top-level `summary`;
the array is the whole report.

```console
$ alcy build --all-targets --json
{"version":2,"command":"build","status":"ok","outcome":"built","configurations":[{"target":"x86_64-unknown-linux-gnu","status":"ok","outcome":"built","cache":"miss","output_path":"out/x86_64-unknown-linux-gnu/hello","stats":{"files":0,"modules":0,"functions":120,"output_bytes":4416},"configuration":{"target":"x86_64-unknown-linux-gnu","backend":"direct","output_kind":"executable","profile":"debug","linker":null,"output":null},"diagnostics":[]},{"target":"aarch64-unknown-linux-gnu","status":"ok","outcome":"built","cache":"miss","output_path":"out/aarch64-unknown-linux-gnu/hello","stats":{"files":0,"modules":0,"functions":120,"output_bytes":4352},"configuration":{"target":"aarch64-unknown-linux-gnu","backend":"direct","output_kind":"executable","profile":"debug","linker":null,"output":null},"diagnostics":[]}]}
```

`alcy build` borrows no target name between the file it produces and
the report it gives; exit code `3` means at least one configuration
failed to build and the bag says why.

## Exit codes

| Code | Meaning |
| --- | --- |
| 0 | success |
| 3 | the build failed. Diagnostics on standard error carry the reason |

## See also

- [`alcy compile`](compile.md) - a single file, no package
- [`alcy check`](check.md) - analyze without emitting
- [`alcy run`](run.md) - build and execute
- [`alcy clean`](clean.md) - remove the build output
- `alcy build --help` - the synopsis for this build
