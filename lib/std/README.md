# The Alcy standard library

The standard library is the `alcy/std` suite: a named set of packages,
one directory per package beside this file. The suite's own
[manifest](alcy.toml) lists the members. Each package's `alcy.toml`
says what the package is and what it depends on, so the member list
and the dependency graph are read from the manifests, not from here.

A package that depends on the library names it in its manifest:

```toml
[dependencies]
"alcy/std/*" = {}
```

`"alcy/std/*"` pulls every member; `"alcy/std/core" = {}` pulls one.

Each package's `prelude.al` is its facade: the re-exports there are
the package's implicit surface, and the modules beside it hold the
definitions, reachable by path. Each package's `README.md` documents
its own contract — what it provides, what it promises, and where the
promises stop — and the standard library's part of the specification
is only what the language itself states about them.

- [Modules](../../docs/spec/modules.md) covers packages, dependencies,
  and how a dependency is staged.
- [Deferred features](../../docs/spec/deferred.md) records what of the
  suite is not implemented yet.
- The language a program is written against is [the specification]
  (../../docs/spec/overview.md); this documentation states what the
  library adds to it.
