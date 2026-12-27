# Samples

Programs written in Alcy, kept because they are worth reading. Each is a
directory with a `case.toml`, which is the same shape as a case under
`e2e/cases`, and the same harness runs them:

```sh
uv run ./tools/check_cases.py --steps=cli,program --cases-root=samples
```

Sharing the harness is the point. A sample that stops compiling, or that
prints something other than what it claims, fails the build — so these
are examples that cannot quietly rot.

Three shapes, in the order a project grows into them:

- A single file: a `main.al` the harness compiles directly. The standard
  library is in scope without a manifest.
- A package: an `alcy.toml` naming its modules and dependencies, and the
  files those names pull in. `[modules]` lists what the package holds,
  `pub` opens a declaration to the module beside it, and
  `[dependencies]` names the standard library a manifest package has to
  spell out.
- A project: a project manifest over member packages, each with a manifest
  of its own. One command builds every member, and the artifacts share
  the project's `out/<triple>/`, one directory per member.

| Sample | Shape | What it shows |
| --- | --- | --- |
| `hello` | file | simplest hello world |
| `fizzbuzz` | file | `for`, `else if`, and formatted `println` |
| `fibonacci` | file | a named function, iterative, printing a formatted table |
| `primes` | file | two functions, an early `ret`, and trial division to a square root |
| `vectors` | file | a `Vec` grown by `push`, read by `at`, and `pop`ped |
| `wordfreq` | file | a `Map` of counts, `.iter()` over an array, and `keys()` |
| `package-tictactoe` | package | three modules - the rules, the drawing, and the game - with `[modules]`, `pub` across modules, and `[dependencies]` |
| `project-temperature` | project | a `units` library and the two commands that share it: `[project]`, member manifests, a path dependency, and building one member |

## What they do not show

They are not a tour of the language. Several things Alcy has are absent
here: no sample builds a `String`, and every one prints line by line.
That is also why these are small — the exercises are the ones a reader
already knows the shape of, so the reading is about Alcy rather than
about the algorithm.

## Writing one

Add a directory with a `case.toml`; a single-file sample carries a
`main.al` beside it, a package sample an `alcy.toml` and its modules, a
project sample a project manifest and its members. A sample's answers go
under `[program.expect]`: `exit` is required; `stdout`,
`stdout_contains`, and `stderr_contains` are optional. The `stdout`
block is TOML, so it is flush-left — TOML keeps the indentation of a
multi-line string, and an indented one would compare against output
that has no leading spaces:

```toml
[program.expect]
exit = 0
stdout = """
2
3
"""
```

A project sample builds its members through the project by adding a `[cli]`
step, and runs one member through `[program] member` — the directory
name of the member whose binary the harness builds and executes:

```toml
[cli]
subcommand = "build"

[program]
member = "c2f"
input = "100\n"

[program.expect]
exit = 0
stdout = "212\n"
```

A `[program] member` needs the project manifest at the case root and the
member directory under it; the member's own manifest declares the
dependency on its sibling by path, the way `project-temperature` does.
