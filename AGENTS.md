# Context

`alcy` is an AOT C++20 compiler (no interpreter/runtime).

- **Host:** Linux (`x86_64`, `arm64`), macOS (`aarch64`, `x86_64`),
  Windows (`x64`, `arm64`).
- **Targets:** Native binaries (LLVM, or `--backend=direct` for x86_64,
  riscv64 and aarch64 Linux debug), WASI (`--backend=direct` with
  `--target=wasm32-unknown-emscripten`).
  Freestanding builds need no `libc` (see `README.md`, "What Alcy is", and
  `docs/spec/ffi.md`).

## Docs

- **Always read first:** `CONTRIBUTING.md` (formatting, tooling, commits).
- **Read as needed:** `src/docs/architecture.md` (pipeline, IR, modules),
  `docs/spec/` (language rules; the record a change is reviewed against — a
  change that revisits a rule amends it), `docs/roadmap.md` (the fixed
  1.0 checklist).

## C++20 & Style Rules

- **Idioms & Memory:** Use C++20 (`std::span`, `std::optional`, concepts,
  designated initializers). Enforce value semantics or smart pointers
  (`unique_ptr`/`shared_ptr`); no raw `new`/`delete`. Default to `const` and
  pure functions.
- **No Exceptions / No RTTI:** Built with `-fno-exceptions -fno-rtti`. Never use
  `try`/`catch`/`throw`, `dynamic_cast`, or RTTI. Prefer using `std::optional`,
  `base::Result`, `base::AutoTaggedUnion`, or diagnostic handlers. Assert
  internal invariants with `DCHECK() / CHECK()` or `src/base/` & `src/debug/`
  logging.
- **Comments:** Prefer self-documenting types/names. Keep comments concise and
  maintenance-focused. Do not justify, narrate, or restate obvious code; never
  leak session/prompt context (BAD:
  `// No std::filesystem, we don't use it here`, `// Per user request`,
  `// Omitted X`).

## Code Generation & Workflow

- **Commit messages:** One self-contained logical change per commit; the
  message must read without the review thread, issue, agent session, or CI
  log. Never narrate process: BAD `fix: address review`, `Verification: e2e
  862 cases pass`; GOOD `fix(codegen): keep the borrow result of a dropped
  temporary`. See CONTRIBUTING.md.

- **Boundaries & Build:** Obey `src/*` module boundaries and the linear pipeline
  in `src/docs/architecture.md`. Add license headers and `BUILD.gn` entries to
  all new files. Use English for all code, comments, docs, and commits.

- **Logs:** For commands expensive to re-run, redirect output to a unique temp
  file; a surprise failure can then be diagnosed from the log instead of a
  re-run:

  ```sh
  LOG=$(mktemp "/tmp/alcy-$(git branch --show-current | tr / -)-lint-XXXXXX"); echo "$LOG"
  uv run tools/lint.py --changed > "$LOG" 2>&1 || tail -n 50 "$LOG"
  ```

  Unix example; adapt on other platforms.

- **Probing the compiler:** for a one-off compile, IR, or assembly probe,
  run `out/build/alcy compile probe.al …` — it never reads `alcy.toml`,
  and the std library is staged by default (`--no-std` opts out). Reserve
  `alcy build` for package and project builds, which require a manifest.

- **Search & Edit:** Scope searches with `rg "pattern" src/ -l` and
  `| head -n 30`. Check `git diff --stat` before full diffs. Prefer `ast-grep`
  over manual edits for repetitive structural changes.
