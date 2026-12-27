# Targets

This page specifies how a package names the targets it builds for, and
what the toolchain does with that declaration. `target.*` values derive
from the target triple; the `#[when]` gate reads them (see
`items.md`).

## The `targets` key

`alcy.toml` may name the targets the package supports, in `[package]`:

```toml
[package]
name = "sys"
version = "0.1.0"
targets = [
  "x86_64-unknown-linux-gnu",
  "aarch64-unknown-linux-gnu",
  "x86_64-pc-windows-msvc",
]
```

Each entry is a triple the toolchain knows (see "Known triples" below).
A spelling the toolchain does not know is a manifest error that names
the known set. `targets` is a list, not a small expression: there is no
way to say "all Linux targets" other than listing them.

## The `[target]` table

`alcy.toml` declares the CPU features the build may use, in a `[target]`
table beside `[package]`:

```toml
[target]
features = ["avx2", "fma"]
```

A feature must be one the toolchain's feature table spells for some
arch; a feature whose arch is not the build's own is an error, so a
package built for several targets keeps its feature promises per
target. The command line's `--feature` adds and `--feature=-name`
removes, applied over the manifest's list. A gate reads the set:
`#[when(target.has("avx2"))]` keeps its item when the build declares
the feature. See `items.md`, "CPU features".

The semantics of the declaration:

- **build**: a package that declares `targets` may only be built for
  targets in the list. Asking for another target is an error before
  compilation starts. A package that declares nothing is built for any
  target the toolchain can emit; declaring nothing is not an error.
  `build` selects several targets the way `check` does: `--target
  <triple>` builds the targets named, one per flag, and `--all-targets`
  builds the package once per target in `targets`, or, if none is
  declared, once per target in the default set below. Given both, the
  named targets are built in addition to the set `--all-targets`
  selects; duplicates are built once. Every artifact lands under the
  target's own directory: `out/<triple>/` for a package, and
  `out/<triple>/<member>/` for a project member.
- **check**: `check --all-targets` checks the package once per target in
  `targets`, or, if none is declared, once per target in the default
  set below. `--target <triple>` checks exactly the targets named, one
  per flag. Given both, the named targets are checked in addition to the
  set `--all-targets` selects; duplicates are checked once.
- **dependencies**: a dependency answers for the targets it declares. A
  dependency that declares no `targets` supports any target. A
  dependency that declares `targets` speaks only for those; building
  the root package for a target outside a dependency's list is an error
  naming the dependency and the target. An escape hatch,
  `--allow-unsupported-targets`, downgrades that to a warning and still
  runs the checks, so a support claim can be tried before the manifest
  is edited. The escape hatch is for this one rule only; it never
  silences an error the compiler itself found.
- A target named by `--target` that the manifest does not declare is an
  error, like asking `build` for it: the declaration is the package's
  promise about what it supports. `--allow-unsupported-targets` turns
  this and the dependency case into warnings and the run proceeds.

`targets` is a statement about this package. It is read from the
manifest of the package being built or checked; a dependency's manifest
is read for exactly these rules and nothing else.

## Known triples

The toolchain knows a closed set of triples. These are the triples the
toolchain can emit code for, and the only ones `targets` accepts:

| triple | `target.os` | `target.arch` | `target.env` | `target.width` |
| --- | --- | --- | --- | --- |
| `x86_64-unknown-linux-gnu` | `linux` | `x86_64` | `gnu` | 64 |
| `i686-unknown-linux-gnu` | `linux` | `x86` | `gnu` | 32 |
| `aarch64-unknown-linux-gnu` | `linux` | `aarch64` | `gnu` | 64 |
| `armv7-unknown-linux-gnueabihf` | `linux` | `arm` | `gnueabihf` | 32 |
| `riscv64-unknown-linux-gnu` | `linux` | `riscv64` | `gnu` | 64 |
| `x86_64-unknown-linux-musl` | `linux` | `x86_64` | `musl` | 64 |
| `x86_64-apple-darwin` | `darwin` | `x86_64` | `none` | 64 |
| `aarch64-apple-darwin` | `darwin` | `aarch64` | `none` | 64 |
| `x86_64-pc-windows-msvc` | `windows` | `x86_64` | `msvc` | 64 |
| `i686-pc-windows-msvc` | `windows` | `x86` | `msvc` | 32 |
| `aarch64-pc-windows-msvc` | `windows` | `aarch64` | `msvc` | 64 |
| `wasm32-wasip1` | `wasi` | `wasm32` | `p1` | 32 |
| `wasm32-wasip2` | `wasi` | `wasm32` | `p2` | 32 |
| `wasm32-unknown-emscripten` | `unknown` | `wasm32` | `none` | 32 |

Two spellings name the same target: `aarch64-apple-darwin` and
`arm64-apple-darwin`.

`host` is accepted wherever a triple is accepted and means the target
of the machine the compiler was built for.

The default set for `check --all-targets` with no `targets` declared is
the table above minus the three `wasm32-*` entries: the six Linux
entries, the two Apple entries, and the three Windows entries, i.e. the
targets the toolchain ships support for on every host. `wasm32-*` is
opt-in: a package names it in `targets` (or passes `--target`
explicitly) when it wants it checked.

Adding a target to this table is a toolchain change, not a package
change: a package can never declare a triple the table does not know,
so adopting a new default never silently reconfigures what a package is
checked against.

## Relationship to the gate descriptor

The descriptor `#[when]` reads is exactly the tuple in the table above
(plus `target.freestanding` from the toolchain file and `testing` from
the invocation). `target.env` is not on argv and is not selectable at
the command line; it follows from the triple, so a build cannot say
`windows` with `env == "gnu"` while claiming `msvc`.
