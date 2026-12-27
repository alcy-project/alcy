# `alcy clean`

Remove the build output a package or project wrote, so the next build
starts cold. `clean` is the verb to reach for when an output directory
has grown into something worth clearing, or when a cache is suspected
of answering from state it should not have.

## Usage

```console
alcy clean [--cache] [--target <triple>]... [--dry-run] [--json]
           [--quiet] [DIR]
```

`DIR` defaults to the current directory; it names a package or a
project. A directory without a manifest is refused, the way the other
verbs refuse one.

## What it removes

The named directory decides. A package cleans its own `out/` - every
artifact, the build cache in `out/.cache`, and the executables a
`test --no-run` left. A project cleans the one `out/` its members share.
A project member cleans its own `out/` and its directory under the
project's `out/<triple>/`, wherever a triple put one; the member does
not reach into the project's shared cache, whose entries are
content-addressed across the whole project.

`.alcy/` is configuration, not build output, and a clean never touches
it. A directory with nothing to remove answers `nothing to clean` and
succeeds, so a clean is idempotent.

| Flag | Meaning |
| --- | --- |
| `--cache` | Remove `out/.cache` only; keep the artifacts. Run from a project member, it removes the project's shared cache, and the report names that path. |
| `--target <triple>` | Remove the named triple's directory only. Repeatable. The cache is shared across triples and stays. |
| `--dry-run` | Report what a clean would remove and remove nothing. |
| `--json` | Report the result as one JSON document, with a `paths` array naming each directory and its size. |
| `--quiet` | Print no result line; diagnostics still print. |

`--cache` and `--target` together are refused: the cache is shared
across triples, so no triple narrows it.

## Exit codes

| Code | Meaning |
| --- | --- |
| 0 | success, including a dry run and a clean that found nothing |
| 11 | the clean failed: the directory names no manifest, or an entry could not be removed |

## See also

- [`alcy build`](build.md) - emit an artifact
- `alcy clean --help` - the synopsis for this build
