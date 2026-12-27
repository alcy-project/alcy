# `alcy new`

Create a new package (or a new project) in the directory the argument
names. `init` is the same scaffold written into the directory you are
already in; the two differ only in where the files land.

## Usage

```console
alcy new [--vcs git|none] [--project <name>] [--full] <directory>
```

The trailing operand names a directory path; the package's name is the
last segment of that path. Nesting works the same way: `alcy new
core/data` creates `core/data/`.

| Invocation | Result |
| --- | --- |
| `alcy new my-lib` | A package named `my-lib` in `./my-lib/` |
| `alcy new core/data` | Creates `core/data/` with the directories it needs |
| `alcy new my-lib/pack` | A package named `pack` in `core/pack/` |

## Scaffold contents

```toml
[package]
name = "my-lib"
version = "0.1.0"
license = ""

[modules]
include = ["*"]

[dependencies]
"alcy/std/*" = {}

[[bin]]
path = "main.al"
```

Plus a minimal `main.al`, and a `.gitignore` naming `out/` and nothing
else when `--vcs git` is selected (the default). `--vcs none` writes
no ignore file. No repository is created. If a `.gitignore` already
exists, `/out/` is appended to it — unless it already ignores `out/`
in any spelling, in which case the file is left untouched; either way
the result line says which happened. `main.al` and `alcy.toml` are
never overwritten: the scaffold stops and reports the collision.

`--full` writes every configurable manifest key instead, including the
bin target's name and the optional tables as comments, plus the three
`.alcy/` config files with their defaults. A `.alcy/` file that
already exists is kept as it is rather than overwritten, and the
result line reports how many were kept. A package in a project joins
the project's identity and takes its config from the project root, so it
gets no `.alcy/` of its own. A project root written with `--full` gets
the three config files and an explicit `default_run` array.

A package created under an existing project's manifest is added to the
project's `packages`, preserving the rest of the file.

## Exit codes

| Code | Meaning |
| --- | --- |
| 0 | the package exists |
| 5 | the scaffold could not be written |

## See also

- [`alcy init`](init.md) - the same scaffold in the current directory
- [`alcy build`](build.md) - the next command you type
