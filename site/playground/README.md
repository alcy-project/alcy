# The Alcy playground

A browser playground for Alcy: edit a program, have it checked, and run it,
with no server behind the page. The page is plain HTML, CSS, and
TypeScript, and the compiler is the project's own wasm module, built
without LLVM through the direct wasm backend.
It is one page of the site under `site/`; the shell around the pages
lives in `site/shared/`, the theme is a site-wide preference there, and
the page is stamped once per language by the site generator.

The built site is deployed to GitHub Pages by
[`.github/workflows/site.yaml`](../../.github/workflows/site.yaml).

## Layout

- `index.html` - the page's template; the site generator stamps one copy
  per language into `site/dist/`.
- `style.css` - the page's own styles.
- `assets.ts` - the deployed page's own directory, resolved against the
  module's URL so the assets stay in one place even when the page that
  loads them lives in another language's tree.
- `app.ts` - the wiring: it builds the modules, connects their callbacks,
  and starts the flows.
- `editor.ts` - the textarea, the highlighted mirror, the line-number
  gutter, and the geometry that keeps the three in step. Highlighting
  starts once the page is idle, so first paint and typing never wait for
  the tree-sitter wasm; the mirror shows plain text until the colors are
  ready.
- `problems.ts` - the diagnostics list, including jump-to-span.
- `output.ts` - the run meta line and the program's two streams.
- `runtime.ts` - the compiler worker, the disposable runner worker, and
  the flows behind the toolbar: Check, Run, Format, Lint, and the
  download of the module a compile answers.
- `samples.ts` - the example picker and the restore-or-default choice.
- `session.ts` - the buffer and selected example kept in `localStorage`.
- `status.ts` - the status line, the compiler indicator, and the Run
  button's busy state.
- `tabs.ts`, `splitter.ts` - the side panel's tabs and the pane divider.
- `elements.ts`, `state.ts`, `types.ts` - the page's elements, its shared
  state, and the shapes that cross module boundaries.
- `highlight.ts` - tree-sitter highlighting through `web-tree-sitter`.
- `textutil.ts` - byte-offset to UTF-16 conversion for diagnostics.
- `wasm-api.ts` - the JavaScript side of the compiler's C ABI.
- `compiler.worker.ts` - owns the compiler wasm module (expensive to load,
  reused across requests).
- `runner.worker.ts` - instantiates one program and runs it (disposable, so
  a program that does not return can be terminated).
- `wasi.ts` - the WASI preview1 host side for one program, kept apart from
  the worker so it is testable on its own.
- `samples/` - the examples shown in the picker, with `samples.json` naming
  them. An entry either names a file here or points at a program under the
  repository's `samples/` suite, which is copied under its site name.

The sources are TypeScript. `tools/site.py build` compiles the whole site
at once to `site/build/` with the pinned `tsc` and copies the JavaScript
and its source maps into `site/dist/playground/` next to the generated
pieces (`site/shared/*.ts` lands in `site/dist/shared/`). The build output
and the vendored binding types are not committed.

## Building and serving

Prerequisites: `bun` and `tree-sitter` on `PATH`, Emscripten (`emcc`)
for the compiler module, and `uv` as everywhere else in the repository.
`config.toml` pins the tree-sitter CLI, the web-tree-sitter binding, the
TypeScript compiler, and bun. The CLI must already be on `PATH`; the
binding and the compiler are installed with the pinned bun into
`out/site-cache/`. Install bun at the pinned series with its install
script or a package manager.

```sh
# Highlighting only; the compiler module is missing and Check/Run stay off.
uv run ./tools/site.py build

# Build the compiler wasm first (the `playground` GN target, which carries
# the direct wasm backend and no LLVM), then assemble the site.
uv run ./tools/site.py build --with-compiler

uv run ./tools/site.py serve          # http://127.0.0.1:8000/
```

`build` reuses the compiler module it finds under
`out/playground/alcy_playground.js` unless `--with-compiler` builds one first;
`--compiler-dir` points it at artifacts somewhere else. `--with-compiler`
defaults to the `playground` target and passes
`alcy_backends=["direct"] alcy_direct_targets=["wasm32"]` to GN; both are
overridable.

The assembled site is:

```text
site/dist/
  index.html                          the landing page (English)
  ja/                                 the Japanese tree (landing, guide, playground)
  shared/     boot.js, site.css, site.js, shell.js, ...
  playground/
    index.html, style.css, app.js, app.js.map, ...
    compiler/   alcy_playground.js, alcy_playground.wasm
    vendor/     web-tree-sitter.js, web-tree-sitter.wasm
    grammar/    tree-sitter-alcy.wasm, highlights.scm
    samples/    index.json and the example programs
```

The page's `index.html` is written by the site generator from the
template in this directory, so the language tree's copy points at this
one `playground/` directory for everything else.

## What the page expects from the compiler module

The module's C ABI is `AlcyResult`, `alcy_check`, `alcy_compile`, and
`alcy_release`, defined in `src/playground/playground.h`;
`wasm-api.ts` carries the site's copy of the struct layout (wasm32:
four-byte pointers, no padding) and is the file to touch if the header
changes. `alcy_compile` returns the program as a final wasm module, not an
object, and `diagnostics` is the `--json` envelope's diagnostic array as
UTF-8 JSON. `src/playground/js/alcy.mjs` is the compiler side's
reference wrapper; the site has its own adapter so the worker split and
the WASI host stay under `site/playground/`.

The module must be the Emscripten `MODULARIZE` build from
`src/playground/BUILD.gn`, whose factory is the global
`createAlcyPlayground` (classic glue, not `EXPORT_ES6`), with the sidecar
`.wasm` next to the glue script, built with `-sENVIRONMENT=web,worker,node`
so the same artifact runs in the page's worker and in the bun smoke test.

The compiled program speaks WASI preview1: it exports `_start` and its
memory, and imports `fd_read`, `fd_write`, and `proc_exit` from
`wasi_snapshot_preview1`. `wasi.ts` supplies those imports (the page
has no input, so a read is the end of input), so the same module also
runs under `bun` and `wasmtime`.

## Deploying

The workflow builds the compiler module, assembles the site, and deploys
`site/dist` with the Pages actions. The site is served from
`https://alcy-project.github.io/alcy/`.

## Compiler artifacts

The site consumes exactly two files from the compiler build:
`alcy_playground.js` and its `alcy_playground.wasm` sidecar, which the wasm
release archive also carries under those names. The Pages workflow builds them
with
`tools/build.py --target=playground --target-os=emscripten --gn-arg='alcy_backends=["direct"] alcy_direct_targets=["wasm32"]'`,
runs `tools/check_playground.py` over the result, and only then assembles the
site, so a broken module fails in CI rather than in the browser.
