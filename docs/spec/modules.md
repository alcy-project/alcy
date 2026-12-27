# Modules, Packages, and Name Resolution

## File and module mapping

- Modules are declared exclusively in `alcy.toml` under `[modules]`, which
  a package must have. `include` specifies module paths (e.g., `["main",
  "utils/io"]` or `["*"]`) mapped to files `main.al`, `utils/io.al`;
  `export` names the public surface (see "Paths and imports"). Module to
  file mapping is 1-to-1. Source paths use `/`; a module path never names
  a build directory. Modules are files; there is no inline module
  syntax. A module's name is the file stem, and a file name that does
  not decode as UTF-8 names no module: the file is rejected with the
  same diagnostic a source file that is not UTF-8 gets.
- Name resolution runs after shadowing desugar (see `values.md`),
  which constrains pipeline ordering (desugar precedes resolution).
- Files not reachable from declared modules in `alcy.toml`
  produce a warning diagnostic, not an error.

## Paths and imports

- The package root is addressed as `package::`; `self::` addresses the
  current module, and a bare head names a child module of it. A
  dependency package is addressed as `<package>::<path>`, where
  `<package>` is the `alcy.toml [package] name` with `-` normalized to
  `_`. There is no parent-relative spelling: every upward reference
  names the root.
- `use a::b`, `use a::b as c`, and `pub use` re-exports are part
  of the language. An import resolves the name through modules, types,
  specs and values in that order, importing a name found in each. The
  segments before the last open modules only: a type is no module, and
  a variant follows its enum, so `use std::core::Result::Ok` names nothing
  any import can carry - `use std::core::Result` puts `Ok` in scope. An
  import naming exactly what an earlier import in the module already
  names changes nothing: the first binding stands and the repeat is
  reported, not refused. Two explicit imports under one name that
  resolve differently remain ambiguous.
- A `use` may also be a statement, in any block. It binds the names it
  imports from the statement to the end of the enclosing block, and the
  block's inner scopes read them the way they read locals. A block
  import is lexical, so it shadows what the module and the prelude
  offer for as long as its block is open, and an inner block's import
  shadows an outer one's; a module the block imports is addressed by
  its name the same way, ahead of this module's children and the
  package's roots (`package::` and `self::` stay reserved). The rules
  are the module's, read against the block: a repeat that names what
  the block already imports is a warning whose first binding stands,
  two imports under one name that resolve differently are an ambiguity,
  and a name a local of the same block declares is the conflict a
  second declaration would be. A use in a block may also sit in the
  block a `comp` context evaluates — a comp block, a comp fn body, or
  an initializer — and the names it binds read there the same way.
  `pub` and item attributes have no block form: a use in a block binds
  locally, so `pub` re-exports nothing and a gate belongs on the
  function that holds it; both are refused at the spelling.
  Glob imports (`::*`) are deferred.
- Default visibility is private: a declaration is reachable only from the module
  that declares it. `pub` opens it to every module of the package; reaching it
  from another package needs the declaring module in that package's
  `[modules] export` list as well. Fields carry their own `pub` and are private
  by default: another module reads, writes, constructs, and destructures only
  the fields a struct marked `pub`. An inherent method follows the same rule per
  method, as does an associated const; a spec method follows its spec, and an
  enum's variants follow the enum. There is no `priv` keyword. Restricted
  visibility (`pub(...)`) is deferred.
- Four namespaces exist: types, specs, values, and modules. A struct
  name may denote both its type and its constructor expressions. A
  spec name occupies its own namespace, so a capability and a
  concrete type may share a spelling: a type position names the type,
  and a bound (`M: Name`) names the spec.
- Resolution order is lexical scope, then module, then the core prelude.
  Ambiguity is a compile-time error. An explicit `use` shadows the implicit
  surface's name, so a name the prelude already offers is still reachable
  explicitly; two explicit imports under one name that resolve differently
  remain an ambiguity. A member rides on the type a module prefix names
  (`module::Type::member`), reading variants, associated functions, and
  associated constants the way `Type::member` does, and a name the prelude
  offers resolves through the package root (`core::Option`).

## Projects

A **project** is a named set of packages, addressed as `<owner>/<project>`
with a member at `<owner>/<project>/<package>`. A dependency is a table
keyed by specifier, so the value carries a source: one segment is a local
directory to include, two name a package of an owner, and three name a
package in a project. There are no projects in projects, so a three-segment
path is always a package. A whole project is `<owner>/<project>/*`; the bare
`<owner>/<project>` is an error, because the two things it could mean are
one character apart. Globbing the project and naming a member of it is
also an error: the selection would name the same package twice.

A project specifier with `path` reads the project manifest at that
directory instead of the embedded project: a glob loads every member
the manifest lists, and a three-segment specifier loads the one
member it names, each through its own manifest. The manifest must
name the project the specifier names, and a member the manifest does
not list is an error rather than an empty selection.

**Every package is opt-in, `core` included.** A program that wants
`Option` asks for `alcy/std/core`. A name in scope then always traces
to a line in a manifest. A selected package that needs another names it
in its own manifest, and a selection missing that edge is an error rather
than a silent addition.

`alcy compile` has no manifest, so it selects the whole project by default
and takes `--no-std` to start from nothing, plus `--deps` in the same
grammar to name members or other packages.

A package has two surfaces:

- `[modules] export` is the **public** surface: what `use` can reach.
  It is manifest-declared.
- The package's root module (`prelude.al`) is the **implicit** surface:
  its `pub` items need no `use`. This is a scope concern, not a way to
  hide an API, which is why it does not conflict with the
  manifest-declared public surface.

A project guarantees that no name appears in two members' implicit
surfaces, so selecting a whole project cannot produce an ambiguity.

**A spec can be sealed to its project.** `[spec] project-only = [...]` in a
package manifest names the specs the package declares that only it or a
package of its project may implement. Every name must resolve to a spec
that package declares, an unknown key in `[spec]` is an error, and an
implementation from outside the seal is an error. A spec the list does
not name stays open.

**A package may opt in to a seal.** `[spec] implement = [...]` lists
the specs another package's seal lets this one implement. Each entry
is a spec name, the list may be empty, and an implementation the list
does not cover is refused where it is written.

The standard library is the `alcy/std` project; the member list and
the dependency graph are declared in the project's own `alcy.toml`.

## Packages

- A binary package declares exactly one `[[bin]]` artifact with an
  explicit `path` in `alcy.toml`; the artifact name defaults to the
  package name. A library package declares one `[lib]` table instead,
  naming its root module the same way. A package holds at most one of
  each; a manifest with neither is an error, and so is a directory
  without a manifest: a directory is a package, and a package says
  which files it is.
- A library builds to a relocatable object with no entry: `main` is
  never required, and entry synthesis wraps one for binaries only.
  Summary-carrying artifacts arrive later; until then a lib artifact
  is an object file, linkable but opaque.
- Path dependencies load from source into the same closed world:
  the pipeline reads each dependency's manifest, stages its modules
  behind a fileless package root named by the manifest name, and
  checks everything together. A dependency addresses as
  `<package>::<path>`, where `<package>` is its manifest name with
  `-` normalized to `_`; a `use` or a qualified path that crosses
  the boundary reaches only the dependency's `[modules] export`
  list, and anything else across it is unresolved.
- Emission stays per package: each build emits its root package
  only, with dependency code compiled in the way staged standard
  library sources already are. Summary-carrying artifacts and
  cross-package compilation follow the whole-program-analysis,
  per-package-emission model (see `deferred.md`).
- Symbol mangling for the Alcy convention is per-signature and starts
  `_A`: the encoding derives from what the symbol names - the module
  path, the owner of a member, the item name, what the item is, and
  the type arguments of the instantiation - so a source name never
  reaches the linker and no two distinct signatures collide.
  `extern "C"` names are unmangled.
