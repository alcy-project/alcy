# Build guide

## Requirements

- GN, Ninja, Clang, LLD, libc++.
- Python 3.14+ managed by `uv` (`uv sync` once after cloning).
- On Linux/macOS, `nix develop` provides all of the above.

## Basic commands

```bash
# Debug build of the compiler:
uv run ./tools/build.py --target=default --mode=debug

# Release build into a separate directory:
uv run ./tools/build.py --target=default --mode=release --build-subdir=build_release

# Build and run the unit tests:
uv run ./tools/run.py --target=tests --mode=debug

# All targets (compiler, tests, benchmarks):
uv run ./tools/build.py --target=all --mode=release

# A release build that keeps its symbols, for a profile:
uv run ./tools/build.py --target=alcy --mode=release \
  --build-subdir=opt --gn-arg=perf_symbols=true
```

`default` builds the compiler group only; test and benchmark executables
are not referenced by any group, so they build solely under `all` (or when
named explicitly, e.g. `--target=tests`).
For a complete list of supported flags and options, pass `--help` to any script.

Build output goes to `out/<build-subdir>/` (`out/build/` by default). A
`perf_symbols` build is the exception to the strip a release build applies:
the binary with symbols is `out/opt/exe.unstripped/alcy`, and `out/opt/alcy`
beside it is the stripped one. It also keeps the frame pointer, which is what
lets `tools/perf_compiler.py callers` walk a stack. See
[performance.md](performance.md) for what to do with it.

## How the LLVM dependency works

The compiler links against prebuilt LLVM binaries built from a private LLVM fork
(`llvm-alcy-fork`). The required version and release tag are configured in
`config.toml` (`llvm_fork_tag`), which serves as the single source of truth
(SSOT).

At GN time, the `//third_party/llvm:setup_llvm` action prepares a ready-to-link
installation under
`out/<build-subdir>/third_party/llvm/install/<debug|release>/` in this order:

1. **Reuse**: if the installation directory exists and its recorded tag matches
   `llvm_fork_tag` in `config.toml`, nothing is done.
2. **Download**: otherwise, a prebuilt archive corresponding to `llvm_fork_tag`
   and the target triple is fetched from the fork's GitHub Releases
   (`llvm-<debug|release>-<triple>.tar.zst`, `.zip` on Windows) and extracted.

To update the LLVM dependency, change `llvm_fork_tag` in `config.toml`. GN and
Ninja will automatically detect the change and trigger `setup_llvm.py` to fetch
the updated prebuilt release.

### Linking the toolchain libraries dynamically

The default configuration links the static LLVM archives and a static libc++,
which is what the shipped toolchain requires (see `verify_static_linkage.py`).
For local iteration, two build args switch to the shared libraries the glibc
fork artifacts also carry:

- `llvm_shared = true` links the install's `libLLVM.so` instead of the
  component archives and rpaths the install, which is cache rather than a
  system prefix. The lld drivers stay static; the dylib does not fold them in.
- `libcxx_shared = true` links the shared libc++ that the dylib was built
  against (`LIBCXX_INCLUDE_DIR` / `LIBCXX_LIB_DIR` name it; the artifact's
  own `include/c++/v1` and `lib` when it ships one). A shared libLLVM
  requires it - the dylib cannot resolve the C++ runtime from the
  executable's static archive.

Both args are off by default and are not what CI checks: `check.py` builds
and verifies the static configurations.

## Platform notes

- **Linux/macOS**: libc++ is used (`-stdlib=libc++`); the `LIBCXX_*`
  environment variables point GN at its headers and libraries.
- **Windows**: the MSVC STL is used (no libc++). Both the compiler and the
  prebuilt LLVM libraries use the static C runtime (`/MT`, `/MTd`); mixing
  runtimes fails the link with
  `lld-link: error: /failifmismatch: mismatch detected for 'RuntimeLibrary'`.
  If you see this error, the LLVM installation was built with a different
  CRT - re-run the setup after removing the stale install directory.
- **WebAssembly**: built with Emscripten (`emcc`/`em++` on `PATH`) targeting
  `wasm32-unknown-emscripten`, using Emscripten's bundled libc++ (the
  `libcxx` GN config is excluded). Always use a dedicated output directory
  (e.g. `--build-subdir=build_wasm --target-os=emscripten`); reusing a native
  output directory leaves stale artifacts behind. Test binaries run under
  `bun`, which must be on `PATH` (`run.py` uses it directly).

### Windows CRT details

The static CRT is a deliberate cross-repo contract, enforced on both sides:

- The fork builds LLVM with `CMAKE_MSVC_RUNTIME_LIBRARY` set from the build
type (`MultiThreaded` / `MultiThreadedDebug`) in `.alcy/configure.sh`.
- This project passes `-fms-runtime-lib=static[_debug]` in
`build/config/src/BUILD.gn`.

One asymmetry is worked around rather than fixed upstream: Clang's
`-fms-runtime-lib=*_debug` still selects the *release* CRT (`libcmt.lib`)
instead of the debug CRT (`libcmtd.lib`), leaving debug-only symbols such as
`_malloc_dbg` unresolved. Until that driver bug is fixed, Windows Debug builds
additionally pass
`-Xlinker /NODEFAULTLIB:libcmt.lib -Xlinker /DEFAULTLIB:libcmtd.lib` (same file,
`linker` config). Do not remove those flags without re-checking the driver
behavior.

To verify which CRT an artifact uses, inspect its directives, e.g.
`llvm-readobj --coff-directives <lib>.lib | grep RuntimeLibrary` should show
`MT_StaticRelease` / `MTd_StaticDebug` for Alcy objects and LLVM libraries
alike.

`verify_static_linkage.py` checks the built binaries on every
platform; on Windows it also refuses a dynamic UCRT/MSVCRT/VCRUNTIME
import, so a build that slipped the static runtime shows up there.

## Troubleshooting

- `gn gen` failures: make sure `gn` and `ninja` are on `PATH`
(`nix develop`, or install them via your package manager).
- Stale LLVM install: delete
`out/<build-subdir>/third_party/llvm/install/` to force re-resolution.
