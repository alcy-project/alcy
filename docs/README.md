# Writing the docs

This directory is the source of the published site under
`site/dist/`; nothing here is published as-is. The build turns it into
pages in three trees — `guide/` (the tutorial and tour), `spec/` (the
language specification), and `tools/` (the command reference) — plus
the landing page and the playground.

## Code fences

Alcy code in this tree is checked when the site builds. The info string
of the fence is the contract, so say which kind of example it is:

| Info string | What the example is | What the build checks |
| --- | --- | --- |
| ` ```alcy ` | A complete program | compiles end to end with the playground's compiler |
| ` ```alcy check ` | A fragment that shows one construct | parses, resolves, type-checks and borrow-checks; no code is generated, so a fragment without `main` is fine |
| ` ```alcy compile_fail ` | An example that must not compile | the compiler rejects it with at least one error; the fence fails if it ever compiles |
| ` ```alcy compile_fail ` | An example that must not compile | the compiler rejects it with at least one error |

Any other `alcy*` info string fails the build and names the three valid
ones. Anything not spelled `alcy...` (`console`, `sh`, ...) is carried
through untouched. A fence that fails says which file and line, and the
error the compiler gave.

A fragment or compile-fail fence renders highlighted without the
run/edit buttons; a complete program keeps them.

## Checking your work

```console
uv run ./tools/site.py test
uv run ./tools/site.py build
```

`site.py test` runs the generator's unit tests; `site.py build` builds
the site and runs every fence through the compiler, so it is the check
to run after touching a page. CI runs both.

How the pages are rendered, and how the compiler is embedded for the
fence check, is documented in `src/ssg/` and `src/docsite/`; `site.py`
is the entry point that wires them together.
