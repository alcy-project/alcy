# Architecture

This document describes the intended architecture of the Alcy compiler
as it stands: a working compiler that translates Alcy source code into
executables. Implementation details may differ while the test suite is
under development; this document is updated when the design or its
architectural contracts change.

This document covers *what* the compiler is and *why* it is structured this
way. For day-to-day build, test, lint, formatting, and contribution rules,
see [CONTRIBUTING.md](../../CONTRIBUTING.md). Detailed subsystem documentation
belongs in `src/docs/`.

## Core design principles

These govern the compiler's implementation. For the principles the
*language* is built to hold - which decide language design questions
rather than code layout - see [principles.md](../../docs/principles.md).

When implementing or modifying any component in Alcy, preserve the following
principles:

- **Clear Responsibilities & Module Boundaries**: Each module should have a
  small, well-defined responsibility and a clear dependency direction.
  Split responsibilities when doing so makes boundaries clearer, and avoid
  coupling modules merely for convenience.

- **Explicit Behavior**: Important behavior should be visible at the call
  site. Control flow, ownership, mutation, and non-trivial work should not
  be hidden behind implicit conversions, operator overloading, inheritance,
  callbacks, or other language machinery.

- **Local Reasoning**: Prefer code whose behavior can be understood from its
  surrounding context without tracing framework machinery, hidden state, or
  distant registration. Prefer concrete data and explicit control flow over
  clever abstractions.

- **Predictable Cost**: Allocation, synchronization, I/O, and other
  potentially expensive work should be explicit where practical.
  Abstractions must not introduce runtime costs that are surprising relative
  to their apparent semantics.

- **Zero-Allocation Hot Paths**: The core compilation loop (lexing, parsing,
  IR transformation, and analysis) must avoid heap allocation on hot paths.

- **Pragmatic Simplicity**: Build only what the current design requires.
  Prefer the simplest design that preserves architectural boundaries and
  makes invariants obvious. Do not introduce abstractions solely to avoid
  small amounts of duplication when the abstraction would obscure behavior
  or couple otherwise independent components.

- **Production-Ready Quality**: Core compiler code must maintain explicit
  invariants, deterministic behavior, robust error handling, and tests
  appropriate to the component. Prototype shortcuts must not become
  architectural dependencies.

- **No Runtime Polymorphism**: Compiler code must not use virtual functions,
  virtual inheritance, or RTTI. Prefer concrete types, enums, tagged unions,
  and explicit dispatch where behavior varies by case.

## Overview

Alcy is a statically-typed programming language with ownership-based memory
management. The reference compiler is written in C++20. It lowers Alcy source
code to LLVM IR for optimized builds, and to its own x86_64, riscv64
and aarch64 objects for native debug builds on Linux, with no LLVM in
the path.

The scope is a single-threaded batch compiler: given source files, it
produces an executable.

In scope:

- Lexing and parsing.
- AST construction.
- IR construction.
- Name resolution, type checking, and ownership checking.
- A linear single-pass compilation pipeline.
- LLVM IR emission and object-file generation, plus direct x86_64,
  riscv64 and aarch64 object emitters for native debug builds on Linux.

Deliberately out of scope:

- Parallel or incremental compilation.
- Language-server functionality in the compiler pipeline; the language
  server is a toolchain module beside the compiler, not a stage in it.
- Build-system dependency tracking.

## Architectural shape

Compilation is organized as a linear sequence of stages. Each stage consumes
explicitly owned or borrowed data produced by the previous stage. Stages do
not communicate through shared mutable global state.

The dependency structure should follow the same direction as the pipeline:
higher-level orchestration may depend on lower-level data structures and
utilities, but lower-level modules must not depend on higher-level policy or
orchestration code.

Where behavior varies by case, prefer explicit data-driven dispatch over
runtime polymorphism.

## Repository layout

The repository is the language and the toolchain that compiles it, and the
two are kept apart: what a program is written against lives at the root, and
what implements it lives in `src/`.

- `docs/` - the language's own documentation: the specification
  (`docs/spec/`), the user-facing guide
  (`docs/guide/`), where the language is going (`principles.md`),
  and the fixed 1.0 checklist (`roadmap.md`).
- `src/` - the toolchain. One directory per module, each with a
  `BUILD.gn`, which is also the unit the language will call a package once
  it is self-hosted. The compiler's stages flow in one line
  (`src/lexer/`, `src/parser/`, `src/analyzer/`, ...), and the tools
  that read source for people sit beside them: `src/fmt/` is the source
  formatter and `src/cst/` its lossless front end - the tools'
  counterpart to `ast/`, built for the linter that will read the
  same tree the formatter does. No compiler target depends on either -
  the dependency direction is the boundary, and gn check holds it -
  and both lean on the compiler's lexer alone. `alcy fmt` reaches the
  formatter from the command line,
  and `tools/check_fmt.py` asks whether the tree is laid out the way
  the formatter writes it, which is all the CI gate asks of it. Its
  blank-line rule keeps consecutive `use` declarations and
  consecutive `const`/`static` declarations together, while separating
  every other module-level item with one blank line; an attribute stays
  glued to the item it marks. `src/linter/` is the static analyzer, `alcy lint`,
  over the frontend: no compiler target depends on it, the cli does, and
  its rules, configuration, and entry points are documented in
  `src/linter/README.md`. `src/lsp/` is the language
  server, `alcy lsp`: it publishes the linter's diagnostics, the
  formatter's edit, the checked struct layouts, the compiler AST's
  outline, and the CST's folds over JSON-RPC, and re-implements none of
  the analysis behind them, and definition and references read the
  checker's recorded resolutions rather than resolving a name again.
  It reads the manifest of a buffer's package, so the tree it checks
  holds the sibling modules and dependencies a command-line build sees;
  a buffer without a manifest, or a staged standard-library source,
  keeps the single-file entry. Definitions, references, rename, and the
  workspace outline follow that tree across module boundaries.
  `src/fuzz/` holds
  the fuzz targets, which need libFuzzer and are therefore outside
  `all`.
  The toolchain's own documentation is in `src/docs/`.
- `lib/` - the toolchain standard library as source projects
  (`std/<member>/`); embedded into the compiler binary and
  injected as prelude modules, never built as separate packages.
- `e2e/`, `samples/` - the acceptance cases. Each case is a directory with
  a `case.toml`: `[cli]` names the compiler invocation and its answer,
  `[program]` the answer of the program it built. `e2e/wasm/` uses the
  same shape for the direct wasm backend; `samples/` holds the programs
  kept as examples.
- `benchmarks/` - the measurement contract: which cases exist and what a
  number from each means. The engine that runs a phase is in
  `src/benchmarks/`.
- `build/` - GN build configuration: toolchains (`build/toolchains/`) and
  compiler flags (`build/config/`).
- `tools/` - the helper scripts: build, run, check, lint, format, package.
  `build.py` and `run.py` drive GN; the `check_*.py` scripts are the
  acceptance suites. They sit beside the sources they drive rather than
  inside `build/`, which holds only what GN itself reads.
- `third_party/` - vendored dependencies as submodules (`fpag`, `fmt`,
  `doctest`, `xxhash`), each wrapped with a `BUILD.gn`. LLVM is a prebuilt
  toolchain downloaded into `out/` by the setup target, not a submodule.
- `treesitter/` - the language's tree-sitter grammar, a second reading of
  `docs/spec/` for editors. A GN `source_set` compiles it, and the site
  generator links the same parse table the editors use;
  `tools/check_treesitter.py` checks it against the specification's
  corpus and against the compiler itself.
- `site/` - the published site: one page tree per language (English at the site
  root, `/ja/` beside it), the shared shell under `site/shared/`, and the
  browser playground under `site/playground/`; the guide under `docs/guide/` and
  the specification under `docs/spec/` are rendered by the site's own generator,
  the library under `src/ssg/` and the tool that drives it, `src/docsite/`,
  which also stamps the landing and playground templates per language and
  compiles every guide fence through the compiler it links. `tools/site.py`
  builds the pages into `site/dist/`, combining those sources with the grammar
  and the compiler's wasm module; `.github/workflows/site.yaml` deploys that
  directory to GitHub Pages.

## Compiler modules

Compilation proceeds as a linear pipeline. There is no shared mutable global
state between stages beyond the data explicitly passed along.

| Module                    | Role                                                                                                                                   | Allocation contract                                                               |
| --------------------------| ---------------------------------------------------------------------------------------------------------------------------------------| --------------------------------------------------------------------------------- |
| `cli`                     | Cli: argument parsing, initialization, and pipeline orchestration.                                                                     | Standard allocation; setup-time work only.                                        |
| `lexer`                   | Tokenizes source files into a token stream.                                                                                                           | Zero heap allocations on hot paths; fixed-width, contiguous token slices.       |
| `parser`                  | Builds a typed abstract syntax tree from the token stream.                                                                                            | Arena-only for AST node construction.                                           |
| `path`                    | Canonical path value type: native-separator folding, lexical normalization, and joining.                                                              | Owned strings; setup-time use only.                                             |
| `ast`                     | Abstract syntax tree node definitions shared by the parser and later stages.                                                                          | Arena-allocated nodes; no independent heap allocation outside the arena.        |
| `ir`                      | Core intermediate representation: functions, blocks, instructions, operands, and types, plus storage that owns them.                                  | Flat, arena-backed storage.                                                     |
| `analyzer`                | Name resolution and type checking on the AST, plus synthetic IR emission for compile-time values that is interpreted and rolled back. Ownership is `borrow`'s, over lowered IR. | No heap allocation on hot paths; comp evaluation is a compile-time query, not part of the steady-state loop. |
| `lowering`                | AST-to-IR lowering: a checked package becomes verifier-ready IR storage, reusing the checked type table in place. Its out-params hand the consumed package and lowered storage back to callers that keep editor views. | Borrows the caller's arena, sources, and interner; owns the storage it returns. |
| `borrow`                  | Ownership checking over lowered IR: use-after-move, borrow exclusivity, assignment to borrowed places, and reference escape.                          | No heap allocation; per-block states live in the pass's own frames.             |
| `opt`                     | The release IR passes: over verified lowered storage, rebuilt through the verifier.                                                        | One rebuilt storage per run; release builds only.                               |
| `overlay`                 | The build's arithmetic checks beside the shared IR: one walk turns the profile's policy into per-instruction entries the backends realize. | One entry table per build; the IR is borrowed, never copied.                    |
| `pipeline`                | Project-level build flow: package discovery, source loading, and per-file stage orchestration. It calls every stage; none calls the next.             | Explicit phase boundaries and arena resets.                                     |
| `pipeline/test`           | The test run: the package under test spliced into one module tree, compiled to one executable, and executed a process per test.            | One executable per run in a scratch directory; owned argument strings.          |
| `testgen`                 | Stands for test generation. The tree a run enters through: `#[test] fn`s gathered from `#[when(testing)]` groups and a driver `main` calling them.                | Owned source text for the driver; AST nodes come from the pipeline's arena.     |
| `cli/test_command`        | The `alcy test` verb: what it refuses (a project, a target that cannot start a process), the selection, the listing, and the per-test report.           | Standard allocation; setup-time work only.                                      |
| `pkg`                     | Stands for `package`. Package manifests (`alcy.toml`) and the toolchain file: parsed bytes, never a file opened.                                      | Arena-backed views; no heap allocation in the model itself.                     |
| `playground`              | The compiler as a host API: `alcy_check`, `alcy_compile`, and `alcy_release` over one source buffer, with the CLI's JSON diagnostics array.           | One pipeline context per call; the result owns malloc'd buffers.                |
| `source`                  | Source file registry: memory-mapped file loading with stable file ids.                                                                                | Mapped files plus small owned tables.                                           |
| `codegen`                 | The backend seam: `Backend`, `EmitRequest`, `Target`, and the dispatch. `capability.h/.cc` in this module hold the one table of availability, target and output-kind capability, automatic selection order, and suggestions; diagnostics stay in the pipeline. Implementations live beside it; the pipeline names only the seam. | N/A - pure queries and dispatch only.                     |
| `codegen/llvm`            | Emits LLVM IR from analyzed IR, and the module to an object, textual IR, or bitcode. `Target` says what it builds for.                                | Local API buffers only.                                                         |
| `codegen/direct/wasm32`   | The compiler's own wasm emitter: verified IR in, a final WASI module out, no LLVM or linker behind it. Reached with `--backend=direct` on a wasm target.      | The module is built in memory, one pass.                                        |
| `codegen/direct/x86_64`   | The compiler's own x86_64 emitter: verified IR in, an ELF64 object out, no LLVM behind it. The native debug default on Linux.                                | One object in memory, emitted in one pass.                                      |
| `codegen/direct/riscv64`  | The compiler's own riscv64 emitter: verified IR in, an ELF64 object or assembly out, no LLVM behind it. The riscv64 debug default on Linux.                  | One object in memory, emitted in one pass.                                      |
| `codegen/direct/aarch64`  | The compiler's own aarch64 emitter: verified IR in, an ELF64 object or assembly out, no LLVM behind it. The aarch64 debug default on Linux.                  | One object in memory, emitted in one pass.                                      |
| `diag`                    | Stands for `diagnostic`. Source spans and richer origins, structured diagnostics and builders, arena-backed bags, and text/JSON renderers.            | Zero heap allocation on hot paths; diagnostic payloads use an injected arena, with cold builder staging. |
| `i18n`                    | Stands for `internationalization`. The languages the compiler reports in, and the catalog that holds every message it can print.                      | Catalog strings are static; the cli owns the composed copies.                   |
| `text`                    | Text primitives shared across stages: escape decoding for string literals, and JSON reading and writing.                                              | Owned strings; cold paths only.                                                 |
| `symbol`                  | Mangling and demangling for linker-visible names, so a source name cannot collide with another package's symbol.                                      | Owned name strings; cold paths only.                                            |
| `fingerprint`             | The caller-delimited byte stream shared by the build cache and the editor's source signature; one digest over the bytes a reader feeds it. | One byte buffer per signature, built on the caller's side of a cache lookup.    |
| `base`, `debug`, `config` | Low-level shared facilities for numeric types, nesting limits, open-addressed tables, diagnostics/assertion helpers, and build-time flags.            | Zero heap allocations, apart from the table slots that grow on demand.          |

Supporting targets include `tests` and `benchmarks`.

Diagnostic presentation is resolved by the `cli` module from the invocation's
`--color` and `--lang` settings. The `diag` renderer receives explicit rendering
options and never probes the terminal or the environment; the shared `term`
facility owns terminal capability detection and the base ANSI sequences. A
`DiagBag` is constructed with the invocation's language and composes each
message from the `i18n` catalog as it is emitted, so a diagnostic carries the
text the user was told rather than a recipe for telling them.

A diagnostic has an optional primary annotation, ordered related annotations,
notes, atomic suggestions, and a closed structured payload. An annotation's
`Origin` names a text document and optional range, an argument, a path, a
configuration choice, or an external process; absence of an origin is explicit
rather than an empty source span. `DiagnosticBuilder` preflights one complete
payload and commits it to the injected arena at its explicit `emit()`. If the
rich payload cannot fit, the bag retains the core finding and marks it
`incomplete`; it never exposes a partial suggestion. Merge and deduplication
preserve and compare the complete payload. The `pipeline` module owns
diagnostic production and storage, while the `cli` module owns diagnostic
emission.

```mermaid
flowchart TD
    cli([cli]) --> pipeline([pipeline])

    subgraph Frontend
        lexer --> parser
        parser --> ast
        ast --> analyzer
        analyzer --> lowering
        lowering --> ir
        ir --> borrow
    end

    subgraph Backend
        borrow --> codegen[codegen: seam]
        codegen --> codegen/llvm
        codegen --> codegen_wasm[codegen/direct/wasm32]
        codegen --> codegen_x86[codegen/direct/x86_64]
        codegen --> codegen_riscv64[codegen/direct/riscv64]
        codegen --> codegen_aarch64[codegen/direct/aarch64]
        codegen/llvm --> llvm
    end

    subgraph Subsystems
        pipeline --> pkg
        pipeline --> lexer
        pkg --> toml++
    end
```

## Dependency direction

Dependency direction is part of the architecture, not merely a build-system
choice.

Higher-level modules may depend on lower-level modules, but lower-level
modules must not acquire dependencies on higher-level orchestration or policy.
New dependencies should have an architectural reason; convenience imports or
shortcuts are not sufficient justification.

In particular:

- Leaf modules such as `base`, `config`, and `debug` must remain independent of
  compiler pipeline stages.
- Core representations such as `ast` and `ir` must not depend on code
  generation policy.
- `codegen/llvm` depends on compiler IR and LLVM APIs, but the IR must remain
  independent of LLVM.
- Pipeline and cli code coordinate stages rather than embedding their
  implementation details into shared lower-level modules.

Avoid cyclic dependencies between modules.

## Intermediate representation

`src/ir` is the central data structure of the compiler. It models programs
as functions containing basic blocks of instructions over typed registers,
with explicit control flow (`Br`, `CondBr`, `Switch`, `Call`, `Ret`) and a
fixed set of opcodes (`src/ir/opcode.h`). Ownership-related operations
(`Move`, `Drop`) are part of the instruction set so later analyses can reason
about them uniformly.

The IR is designed around explicit data representation, stable indexing, and
invariant-preserving construction.

Key design points:

- **Interned types**: Every type reference is a `TypeIdx` into a unified type
  table (`TypeNode`: a `TypeTag` plus optional metadata for the composite
  kinds). Primitive tags are pre-interned in tag order; composite types
  (`Struct`, `Enum`, `Array`, `Slice`, and the structural `Ref`/`Tuple`
  shapes) are created through builder factories.

- **Tagged operands**: An `Operand` carries its type reference together with
  its tagged payload so the tag and payload cannot drift apart. Dispatch uses
  the corresponding tag and checked accessors.

- **Structural verification**: `verify_storage()` checks structural invariants
  including index bounds, single-definition of registers, terminator placement,
  and per-opcode operand shapes. It returns
  `base::Result<void, VerificationError>`. The emitter runs verification in
  debug builds before LLVM verification.

- **Invariant-preserving construction**: Important structural invariants
  should be enforced by types, builders, and construction APIs where
  practical, rather than relying solely on comments or post-hoc validation.
  Index ranges must reference consecutive entries. Multi-entry ranges are
  built with `SeqBuilder`, which enforces contiguity; blocks requiring forward
  references use explicit backpatch setters.

Two representation decisions sit beside these points:

- **Large aggregates live in memory, not in a value.** A type whose
  size reaches `IN_MEMORY_AGGREGATE_BYTES` (4096) is never an SSA
  value: its register holds the address of a frame slot, a read
  materializes the load, and a call passes the slot - a parameter
  crosses as a pointer to the caller's slot, and a result crosses in
  a slot the caller names as argument zero. The threshold is a
  compiler decision rather than a target's: past a bound, one
  target's instruction selector cannot build the value and the
  compiler died inside it, and 4096 keeps the memory path one shape
  while the values that stay in registers stay small.
- **An ownership end is placed per place, per CFG path.** Lowering
  journals an end site for each place that leaves scope and records
  `Move` markers and stores; the drop pass solves ownership per place
  over the CFG - owned, moved, or maybe - appends an end where every
  path owns, splits edges where the paths differ, and decides a
  still-maybe state at run time behind a per-place flag. A place is a
  local plus a path of steps (a field index, a tuple slot, or an
  enum's variant and payload field), and the journal, the drop walk,
  and the borrow pass read the same path back. A match's
  whole-scrutinee move carries `subsumes_parts`, the one flag that
  lets a whole move subsume the part moves its arms placed; lowering
  sets it there and nowhere else.

The detailed IR construction contract, opcode conventions, and storage layout
are documented in [ir.md](ir.md).

## Memory & lifetime model

The compiler uses explicit ownership and phase-based lifetimes to keep
allocation behavior predictable.

- **Arenas & bump allocators**: AST/IR nodes, symbols, and instruction
  structures are allocated sequentially within fixed-size, chunked bump
  arenas (`core::bump_arena`) rather than by individual `new`/`delete`.
- **Identifier interning**: A run interns each distinct name once in the
  IR's name table (`ir::SymbolTable`) and refers to it through a 32-bit
  `str::StringPoolId`. A name parsed from a source is held as a view of
  the bytes that spell it; only names whose bytes do not outlive the call
  -- a decoded string literal, a synthesized message -- are copied. The
  empty name has the id default-constructed handles carry, and a table
  that reaches its budget is reported rather than left to exhaust memory.
- **Per-file lifetime resets**: The pipeline clears the underlying bump arena
  at defined phase boundaries between files, eliminating individual node
  deallocation.
- **Explicit ownership**: Ownership and lifetime relationships between
  compiler data structures must remain clear across module boundaries.
  Non-owning views must not outlive the storage they reference.
- **The process allocator is the compiler's**: `src/base/allocator.cc` replaces
  the global `operator new`/`delete` forms, including aligned and nothrow
  overloads, with a per-thread size-class cache. Classes step 16 bytes to 256
  and 64 bytes to 4 KiB; a block carries a 16-byte header naming its class, a
  request above the largest class or with alignment above 16 bytes falls through
  to the system allocator with the same header, and free lists and chunks are
  per thread and never handed back. Sanitizer builds keep the system allocator.
  The wasm build keeps the system allocator as well: its allocator contract was
  measured only against the native one, and a bounded nothrow-interface mismatch
  there once surfaced as an invalid size-class read on free, so the override is
  compiled out of the wasm build the way the sanitizer builds are and the test
  suite runs there on the system allocator. The change sits below the arenas and
  containers, which keep their interfaces.

The allocation model is an architectural contract on hot paths. New
allocating mechanisms in lower-level infrastructure require explicit
consideration of their effect on these contracts.

## Exception and RTTI policy

- The compiler is built with `-fno-exceptions`. Errors and expected
  recoverable failures are reported through `base::Result<T, ErrorCode>`-style
  return values or diagnostics. C++ exceptions are not part of compiler
  control flow.
- The compiler is built with `-fno-rtti`. Runtime polymorphism is not used
  in compiler code: no virtual functions or virtual inheritance. Where
  behavior varies by case, use concrete types, enum dispatch, or tagged
  unions.
- The vendored LLVM fork is itself built without RTTI and without exception
  handling; compiler code interacting with LLVM APIs must not assume either
  facility is available.

## Validation & error model

Validation happens at trust boundaries - the public API of each module -
and nowhere else by default. The contract is:

- **Public API is checked-only.** Every public entry point that accepts
  externally supplied or independently constructible data returns
  `base::Result<T, E>`; there is no public unchecked API. Unchecked
  implementations live in private headers or `.cc` files.
- **One rule chooses `E`.** A module-local error type when the caller must
  handle the failure programmatically (`path::PathError`,
  `ir::VerificationError`, ...); `diag::Reported` when details are accumulated
  in a `DiagBag` and only success/failure crosses the boundary. The
  `diag::Fallible` container alias is not used: the error type is spelled out in
  every signature.
- **Verifiers are pure.** `verify_*` functions return
  `base::Result<void, VerificationError>` (or a validated artifact) and never
  mutate input, perform I/O, log, write to a `DiagBag`, or touch global
  state. Public entries convert a verifier failure into a diagnostic and
  return early.
- **Verified artifacts cross hot paths.** Where several consumers need the
  same guarantee, the validating entry returns a proof-carrying type
  (`ir::VerifiedStorage`) so downstream stages do not repeat the full
  verification. Pure `verify_*` checks without a proof type
  (`ast::verify_file`, `lexer::verify_token_stream`,
  `analyzer::verify_module_tree`) run once at the producing or
  consuming boundary. Local index/range invariants remain `DCHECK`s.
- **Responsibilities.** The `cli` parses argv, validates flag values,
  builds `CliConfig`, dispatches, and maps exit codes; it performs no
  semantic validation of source, manifests, module graphs, or IR.
  Pipeline entries validate their raw request once and pass validated
  targets down, so the same check is never implemented twice.

## Pipeline & data flow

```text
Source bytes
   │
   ▼
[ Lexer ]          -> token buffer
   │
   ▼
[ Parser ]         -> AST
   │
   ▼
[ Analyzer ]       -> checked AST
   │
   ▼
[ Lowering ]       -> verified IR
   │
   ▼
[ Borrow ]         -> ownership-checked IR
   │
   ▼
[ codegen ]        -> the backend seam
   │
   ├─▶ [ codegen/llvm ]         -> LLVM IR / object code
   ├─▶ [ codegen/direct/wasm32 ]  -> a final WASI module
   ├─▶ [ codegen/direct/x86_64 ]  -> an ELF64 object, no LLVM
   ├─▶ [ codegen/direct/riscv64 ] -> an ELF64 object or assembly, no LLVM
   └─▶ [ codegen/direct/aarch64 ] -> an ELF64 object or assembly, no LLVM
```

A stage never calls the one that follows it: `pipeline` calls each in turn,
and passes the output of one to the next as a value. That is what keeps a
stage's dependencies to the ones below it - `analyzer` reads parsed items and
cannot lex, and the thread count and the order diagnostics merge in belong to
`pipeline`, which knows how many files there are, rather than to the stage
that happens to read them.

1. **Lexing** - `lexer` reads a raw source view and produces a flat token
   buffer; tokens store fixed-width source offsets rather than line/column
   strings.

2. **Parsing** - `parser` consumes the token buffer and emits a typed AST
   into the module's arena. Analyzer builds the checked type table and
   emits temporary synthetic IR only to evaluate comp values; the
   published IR is built in lowering.

3. **Semantic analysis** - `analyzer` resolves names and checks types on
   the attributed AST:

   - **Name resolution**: mapping names to declarations.
   - **Type checking**: computing and verifying type signatures.

4. **Lowering** - `lowering` turns the checked package into IR, consuming
   the type information above. Typed high-level desugars (`?`,
   `match` lowering, loop lowering) run here. Constant evaluation runs
   on one IR through the interpreter: `const_ir_eval.cc` emits a
   synthetic function against the shared `StorageState`, carrying
   compile-time values in a side table via `CompValue` and
   `tag_register`, and `comp_eval.cc` drives it from both the checker
   and the lowering. Every comp site uses this path - const
   initializers, comp bodies, comp blocks and for/if, constant
   splices, method calls with `&mut` receiver write-back, and expansion
   bodies. `CompStrByte` reads a compile-time string at a runtime
   index inside the interpreter. An IR failure carries its instruction
   index; the emitter records a local range per expression so the
   diagnostic points at the expression that emitted the failing
   instruction. The ranges die with the synthetic function, so no span
   state enters the published IR or the passes that renumber it. The AST
   comp evaluator and the differential engine pair are gone; published IR
   is low only. The
   multi-level direction is realized as phase-specific semantic values
   on one opcode set rather than a separate high-level body list, so
   no re-interning from AST is needed and `take_state` stays the only
   handoff. A comp call reads the callee's body and checked tables from
   the module that defines it; the call's own arguments stay in the
   caller's module. The rollback checkpoint rebuilds the indexes derived
   from the surviving type table after dropping the speculative function.

5. **Ownership analysis** - `borrow` tracks `Move`/`Drop` instructions
   across the control-flow graph to enforce single-ownership guarantees.
   It is the stage after lowering, not part of the analyzer.

6. **Code generation** - the backend walks verified basic blocks and
   lowers Alcy IR operations to LLVM IR. The program runtime — `alloc`,
   `dealloc`, the panic handler, and `sys::write`, over libc, each under
   its runtime symbol — is
   defined in that same module, so a build
   spawns no compiler for it and it is optimized with the program. The
   direct x86_64, riscv64 and aarch64 backends write the object
   themselves for native debug builds, with their own runtimes and the
   shared ELF writer.

A test run walks the same stages over a different tree, and it is the only mode
in which the items a stage reads are not the ones the package's files declare.
Before name resolution, `pipeline` resolves the package's `#[test] fn`s: the
`#[when(testing)]` groups were spliced into their modules at parse time, and
each test is gathered into a public copy in the module that wrote it. The module
the run enters through keeps its items and not its entry point, and a generated
module supplies the entry point that calls the selected tests in order. Nothing
below that step changes, which is the point: a test resolves its module's
siblings and dependencies exactly as that module does, so it is resolved,
lowered, and emitted by the same code as the program it belongs to. The run then
starts the resulting executable once per test and reads each status as that
test's verdict. A build, a check, and a run of the package drop gated items at
parse time and stop where they already stopped.

Each stage should expose the minimum data needed by the next stage. A stage
must not reach backward into another stage's private state as a shortcut.

A stage's scratch is sized once for the run, and the unit of work clears the
part of it that unit owns. Tables a stage indexes by a global index - by
register, by block, by module - are sized for the whole package, so a table a
function rebuilds or rewalks before looking at its own work makes the cost of
one function grow with the size of the package, which is the shape that turns
a large package from slow into unusable. When a stage needs a per-function
answer to a question about the package, it gathers the answers once and reads
them from a table. The stages that hold such a table say so where they
declare it, and the trace is what says whether it is still being walked.

The frontend's stages are the unit of work for parallelism, one function per
thread, in the order that makes each one independent of the one before it.
That order comes from measurements; one stage is blocked by a data structure
rather than scratch. A target without threads runs each of those units inline,
which is why none of them needs a second path.

## IR optimization

`opt` runs after borrow checking when optimization is enabled. Its passes
rewrite verified IR and rebuild it through the verifier, so every backend sees
the same optimized program. `OptimizationTable` is a side table beside the IR:
it carries advisory facts that a backend may use or ignore. When `optimize` is
off, no pass runs and no table is built.

## LLVM integration

The compiler links against a private LLVM fork
(`third_party/llvm`; see [build.md](build.md)).
The LLVM dependency is an implementation detail of the active code-generation
backend; compiler IR must remain independent of LLVM-specific types and
policies.

Only the libraries required for IR construction and emission are used. The
fork is consumed as prebuilt static libraries keyed by `llvm_fork_tag` in
`config.toml`. Build and platform details are documented in
[build.md](build.md).

## Verification

Verification is layered by bug class, and no layer substitutes for another. A
compiler can be memory-safe, crash-free, and still lower a program to the wrong
value, so each layer names what it can see. The rationale is the layer table
below, and the rejected alternatives are the layers it does not list; the
contributor-facing rules are in
[CONTRIBUTING.md](../../CONTRIBUTING.md#testing-rules).

| Layer | Oracle | Runs in | Claims |
| --- | --- | --- | --- |
| Unit tests | An explicit expected value | every build | One named input produces the stated result |
| Property tests | A relation between two computations | every build | The relation holds for every input, or names a counterexample |
| Hostile input | The call returns | every build | A generated or random input does not crash or trip a sanitizer |
| Sanitizers | AddressSanitizer | every debug build | No use-after-free, no out-of-bounds access |
| Sanitizers, generated code | AddressSanitizer over Alcy's output | `ci.yaml`, on Ubuntu | A wrong code-generation decision is not a memory bug in the program it emitted |
| Fuzzing | Coverage-guided mutation | on demand | No input reaches a state the existing oracles miss |
| Coverage | A recorded baseline | `ci.yaml`, and `check.py` | Line coverage of `src/` did not decrease |

All but fuzzing run in CI. The sanitizers on the compiler's own output and the
coverage ratchet have an answer for every input, so running them on every
change is worth its cost. The fuzzer's answer depends on where its corpus
has got to, so a per-push run would mostly re-verify what it already
knows.

CI asks the checks as their own jobs (`ci.yaml`, `build.yaml`), every job
running on every event, and `tools/check.py` runs the union as one local
pass, so the check a contributor runs is the check the server runs. Which job
each check lives in is recorded beside the workflow definitions.
`tools/measure_checks.py` times every check against lint, the largest, and is a
report rather than a check.

Two properties of this shape matter more than the table:

**A property test routes through an independent implementation where one
exists.** `symbol::mangle` is verified by `symbol::demangle` round-tripping, so
an encoder that lost or conflated a field cannot have it invented back. Where no
second implementation exists, the property is a fixed point or a
self-consistency of the output. A test that re-asserts the implementation it
covers cannot fail and is not written.

**A deterministic generator, not a fuzzer, is the regression test.** The
hostile-input layer is seeded, so a failure is reproducible from the seed and
can be reported as a bug with a command line. libFuzzer is for finding new
inputs; a crash it finds is checked in as a seed plus a unit test, because the
artifact alone is only replayed by a fuzzer.

The recursion budget is part of this design rather than a detail of one pass:
`base::MAX_NESTING` is shared by the parser, the analyzer, and the lowerer
because it is a property of the language, so a program accepted at one limit is
accepted at all of them. The parser and the analyzer both need it and neither
subsumes the other - a long operator chain parses in a loop, so it is shallow to
the parser while building a tree the analyzer then walks.

Tests reach the compiler through in-memory sources (`pipeline::check_source`,
`tests::add_sources`), so a case that has text does not create a directory. That
keeps the test hermetic and keeps most cases out of the failure modes a shared
temporary directory brings; a real directory is reserved for testing the
filesystem or writing an output artifact.

## System invariants

- **User-input robustness**: Invalid Alcy source must result in diagnostics,
  not an assertion, undefined behavior, or process crash. Internal compiler
  invariant violations may fail fast.

- **Deterministic behavior**: Given the same source, target, compiler flags,
  and dependency versions, compilation must not depend on incidental
  nondeterminism such as iteration order, wall-clock time, or mutable
  process-global state.

- **No ambient inputs**: Builds must not depend on per-user machine state:
  environment variables, ambient locale, wall-clock time, or user identity.
  Every such input must be explicit (CLI flags, manifest, or source) so
  that identical inputs reproduce identical results on any machine.
  Known exception: a native executable's link resolves the host's C
  runtime and SDK from the host installation and its SDK environment
  variables, so that artifact alone is not yet reproducible across
  machines; every output kind that does not link is. The resolved path
  is reported by `--json` as `link_sdk`.
  Diagnostic messages render in English by default; other languages are
  selected only through an explicit `--lang` flag (never ambient
  locale), and each message is identified by its own catalog key rather
  than by the diagnostic code it happens to be reported under, since
  most codes carry more than one wording. Known tension: rendered
  source paths are currently absolute; workspace-relative rendering is
  future work, not a silent exception to this rule.

- **Configuration layering**: each build dimension lives in exactly one
  place. The manifest (`alcy.toml`, versioned and shared) declares what
  is built: targets, dependencies, and package identity. `.alcy/` beside
  it holds how the goal package is built on this machine: the link
  driver and its arguments in `toolchain.toml`, and the named build
  profiles in `profile.toml`; a dependency's `.alcy/` is
  never read. CLI flags carry invocation-scoped, user-specific
  configuration: presentation (`--color`, `--lang`, verbosity), local
  paths, parallelism, and the selection of a build profile, whose
  individual keys a flag may override. A setting that changes what the
  generated program means belongs to a profile, which is selected on
  the CLI; settings that only choose an artifact or a machine are not
  profile keys. The backend family is the one exception: a profile may
  request it (`auto`, `llvm`, or `direct`) because capability depends on
  the target and output kind, a `--backend` flag overrides it for one
  invocation, and automatic selection resolves `auto` from the target,
  output kind, and optimization setting. No dimension is configured in
  both places without a documented precedence, and environment variables
  are never a
  behavioral input channel, other than the host SDK discovery named as
  an exception under "No ambient inputs" above.

- **Deterministic output**: Where the toolchain permits deterministic
  emission, identical inputs and build configuration should produce
  reproducible LLVM IR and object output.

- **No shared mutable pipeline state**: Compilation stages communicate
  through explicit inputs and outputs rather than mutable global state.

- **Explicit phase lifetimes**: Per-file and per-phase state must have clear
  ownership and reset points. A later stage must not rely on accidental
  lifetime extension of earlier stage state.

- **Invariant enforcement**: Structural invariants should be checked at the
  boundary where they become required, rather than relying on downstream
  consumers to recover from invalid state. See *Validation & error model*.

- **No untracked allocation**: New allocating utilities in low-level
  infrastructure must be evaluated against the zero-allocation contracts of
  the hot-path stages.

- **The wasm shadow stack is sized by the program, not pinned**: the
  direct wasm backend runs every function on a shadow stack placed
  between the data segment and the heap. The reserve is the sum of the
  frames the emitted functions take plus the entry wrapper's result
  slot, rounded to 16 bytes, never below 64 KiB and never above
  64 MiB, and every bump - a frame prologue, the entry wrapper's
  result slot, a variable-length `Alloca` - compares against it and
  panics with `stack overflow`. A program whose frames fit natively
  therefore runs identically on wasm.

## Scope beyond the current compiler

The following do not have a committed design:

- Parallel and incremental compilation.
- Custom memory management beyond the current arena model.
- Replacing LLVM/the system linker with a direct backend on the remaining
  targets.
- Advanced optimizations and whole-program analysis.
- Language features beyond the implemented subset (defined in `docs/spec/`,
  which is normative for language behavior).

These are intentionally left open until the current architecture
provides a stable foundation for evaluating them.

## Bootstrap vision

The long-term project goal is to self-host the toolchain: once the
compiler, build system, core/alloc/std libraries, and surrounding tools
(formatter, linter, LSP, setup action) are complete, the entire toolchain
is rewritten in Alcy and the C++ implementation retired. The grammar in
`treesitter/` is written in JavaScript because tree-sitter generates its
parser from it, so self-hosting means a grammar for the grammar rather
than a rewrite of this one.

This is outside the current architecture. Production code must not depend on
self-hosting assumptions, and the C++ implementation remains authoritative
until a bootstrap is deliberately introduced.
