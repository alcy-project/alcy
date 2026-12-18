# Performance guide

How to find a cost in the compiler, show that it is there, and show that a
change removed it. `tools/perf_compiler.py` runs the measurements; this document
is the loop they are steps in.

Everything here measures the compiler. The execution time of the binary the
compiler emits is a different domain with its own suite - the program suite in
`benchmarks/suites/program.toml`, driven by `tools/bench_program.py` (see
`benchmarks/README.md`) - and it is the acceptance instrument for a change to
the generated code. Measurement is split into three domains (compiler as a
process, compiler in process, emitted program); CI gates nothing on time, only
on the shape of a run, and an emitter optimization is accepted on the program
suite's figures, not on this document's.

The document keeps two kinds of facts apart. The loop, the shapes, the
decisions, and the ledger of what was tried are kept because a reader needs
them tomorrow; a snapshot of the current profile is not kept at all, because
the tree is the only place it is true and the tools reproduce it from there.

## The number that decides

Retired instructions. callgrind prints the work a program
did: the same number on every run, on a quiet machine and on a busy one, and a
cache miss adds cycles to a run rather than instructions. Wall clock moves with
the machine, so it answers the second question and not the first; a
timing is a report rather than a check, and never a gate. The CI gate
counts them with callgrind instead (`--tool=callgrind`), because hosted
runners expose no performance counters; callgrind needs no PMU and the
count it reports does not move between runs anywhere.

Two questions, two measurements:

- *Is there work to remove?* Instructions against a generated package.
- *Did removing it help?* Wall clock, two binaries, alternating runs, the
  minimum of N (`tools/perf_compiler.py ab`).

A cost that grows faster than the package is the one worth finding. A cache
miss cannot make an instruction count grow, so per-module instructions that
rise with the module count are work that no module asked for.

## The loop

### 1. Scale the shape

```bash
uv run ./tools/perf_compiler.py scale --shape plain --sizes 300 600 1200
```

This writes the same package at each size under `out/perf/`, runs `alcy check`
on it, and reports instructions per module and the growth between sizes:

```text
  modules  instructions  per module   growth
      300        132.4M      441.3K        -
      600        260.5M      434.2K    0.984
     1200        517.2M      431.0K    0.993
per module = 459.3K + -24 x modules; the run is a fixed base
```

`growth` is the per-module cost relative to the previous size, and 1.00 is a
cost proportional to the package. The term worth finding is a growth that
stays above one and rises across a doubling; the fit line splits the run into
the part every module pays for and the part that grows with it. A slope at or
below zero is the usual result and not a measurement error: startup, artifact
resolution, and the summary sweeps are fixed work, so they amortize as modules
multiply. Run every shape before concluding a run is linear - a change that
moves one shape's constant proves nothing about another's.

Memory reads the same way: `perf_compiler.py rss --shape plain --sizes 300 600
1200` prints peak RSS per module, and its fit's slope is at or below zero.
Read the marginal and not the total, because the base is the runtime and the
heap the first modules touched.

The formatter and the linter are measured through `--subcommand`:

```bash
uv run ./tools/perf_compiler.py scale --subcommand 'fmt --check' --sizes 300 600 1200
uv run ./tools/perf_compiler.py scale --subcommand lint --sizes 300 600 1200
```

Both are linear. Only `check` has its corpus validated first: a formatter
rewrites files and exits non-zero on a package it would change, and a linter
reports findings, so both are measured as they run.

An axis an existing corpus already spans needs no rebuild. `series` measures
the corpora named on the command line and prints instructions and peak RSS
per unit, with the growth between neighbours:

```bash
uv run ./tools/perf_compiler.py corpus --shape inst --modules 1 --width 1024
uv run ./tools/perf_compiler.py series --subcommand check \
    --units 256 512 1024 --unit width out/perf/inst-w256 \
    out/perf/inst-w512 out/perf/inst-w1024
```

```text
    width  instructions    per unit   growth    peak RSS   per unit   growth  corpus
      256         27.0M      105.6K    0.897      62076K     242.5K    0.498  inst-w256
      512         54.8M      107.0K    1.013      64204K     125.4K    0.517  inst-w512
     1024        125.9M      123.0K    1.149      68976K      67.4K    0.537  inst-w1024
growth is the cost ratio over the unit ratio: 1.000 is linear
```

The shapes exist to put weight where a cost can hide, and a corpus whose
modules do not mention each other would not:

| shape | what it stresses |
| --- | --- |
| `plain` | the shape a real module has: named types, methods, a variant enum, a match, a loop, string literals, and a call to every other module from `main` |
| `generic` | one generic type per module, whose two instantiations own storage and drop it |
| `drop` | a type that owns storage, so finding a destructor is part of checking every use |
| `adapt` | a function value crossing a call: the checker resolves the named function and the lowerer keys the closure it becomes |
| `closure` | closures that borrow an enclosing local, so capture addresses are seeded before a function runs |
| `print` | a staged io call per module, so every call site asks the module tree whether the callee is the toolchain's |
| `comp` | compile-time calls, answered during checking and again while lowering |
| `compir` | synthetic IR with an indexed loop, a pooled string slice, and a payload enum match: the paths `comp` does not exercise |
| `inst` | one distinct instantiation of one generic per binding: the instance-list axis (`--width`) |
| `wide` | one function declaring `--width` names with a block per name: the name-set axis |
| `arms` | an enum with `--width` variants and a match naming each: the coverage axis |
| `args` | one function whose parameters share the one line that declares them: every finding renders against that line |
| `find` | one finding per line while the text a finding names stays short |

Four axes sit outside the module count, and each measured linear when it was
put in:

- **One body's size.** By default `main` names every module, so its per-item
  work is indistinguishable from package-scale work; `--main-calls` fixes it,
  and an added statement then costs the same at every size. A per-line cost
  that climbed with the body would be a scan over what the body already holds.
- **Depth.** Nesting is capped at `base::MAX_NESTING`, and the checker names
  the limit at about 84 nested `if` statements, so no input carries a scope
  chain long enough for a walk over it to add up; under the cap a level costs
  the same at either end.
- **Width.** A walk climbs the names in scope, not the scopes, and the
  per-name cost is the same at every count.
- **Errors.** The `args` and `find` shapes pile findings onto one file; what
  they cost is in the ledger.

### 2. Localize it

Build a release binary that keeps its symbols. The knob exists, so no edit to
the build is committed and none is reverted afterwards:

```bash
uv run ./tools/build.py --target=alcy --mode=release \
  --build-subdir=opt --gn-arg=perf_symbols=true
```

The binary with symbols is `out/opt/exe.unstripped/alcy`; `out/opt/alcy` beside
it is the ordinary stripped one. Then:

```bash
uv run ./tools/perf_compiler.py profile out/perf/plain300 out/perf/plain1200 \
  --binary out/opt/exe.unstripped/alcy
```

This records the same shape at two sizes, reads each symbol's self time from
`perf report`, and reports it per module at both sizes, largest growth first. A
symbol whose per-module cost rises is the one to read. For a closer look at one
size:

```bash
perf record -F 999 -g --call-graph dwarf -o /tmp/p.data \
  out/opt/exe.unstripped/alcy check -j 1 out/perf/plain1200
perf report -i /tmp/p.data --stdio --no-children --percent-limit 1
```

A sample says which symbol to read; it does not say how many instructions the
symbol costs, and inlining can leave the top of the table without a name. For
that there is callgrind, which counts instead of sampling:

```bash
uv run ./tools/perf_compiler.py costs out/perf/plain1200 --limit 25
uv run ./tools/perf_compiler.py costs out/perf/plain1200 --callees 'DropElaborator::run'
```

The count is exact and does not need symbols, at the cost of a run an order of
magnitude slower, so it comes after `scale` has said there is something to
remove. The dump is written under `out/perf/` and stays usable
with `--dump`, which compares two rounds at the speed of a parse.

Two traps:

- Inlining folds a callee into its caller. Profile the tree you are changing,
  and read a symbol's self time rather than its children.
- A cost proportional to the package is not growth. One-time work, and work on
  a `main` that grows with the package, both look like a rising per-module
  number in a single pair of profiles; the fixed-`main` shape tells them apart.
- A sample is a cycle, not an instruction. A symbol whose share rises may be
  doing the same work with worse locality, which no table removes; `scale`
  says whether there are instructions to remove, and `profile` only says where
  to look. A symbol whose per-module wall time does not move is the tell.

### 3. Read the code for the shape

A function whose per-module cost rises is asking a question whose answer got
more expensive, so look for the question rather than the instruction. Every
cost found this way so far was one of these:

- **A question answered by walking the package.** "Which declaration owns this
  type?" was asked once per method call, field read, match, and diagnostic, and
  answered by scanning every nominal. The fix is a table filled where the entry
  is created or completed; when the walk returned its first match, the table is
  filled so that the first entry of a key wins.
- **A request that re-scans what it could look up.** Generic instantiations
  were matched against every instance the package had minted, generic impls
  against every module's items, drop glue against every method, a loaded name
  against every loaded file, a module against every sibling.
- **A scan per item of input.** The keyword table was compared against every
  identifier, and the file selection was re-scanned once per file.
- **Addresses as keys.** An address as its own hash shares its low bits with
  every other aligned key, so a power-of-two bucket count sends them to every
  k-th bucket; mix the bits before the bucket is picked.
- **Per-call temporaries.** Sets, stacks, and projected lists built in fresh
  vectors per block per iteration. Keep them as members, clear them where they
  are used, and assign into a row rather than moving out of a temporary: the
  capacity stays and the sweep stops allocating.
- **A call frame around a handful of instructions.** A function whose body is
  one comparison, one reservation check, and one call still pays a frame on
  every entry when it is left out of line, which is a quarter of its own cost
  at a hundred calls per file. A definition in the class body does not decide
  this: the optimizer outlines what it likes. Mark the cheap case
  `[[gnu::always_inline]]` at the call site and leave the rest behind a
  `<name>_slow` or `<name>_indexed` function. Forcing this on the cursor
  tests, the arena appends, and the forwarders of the hot paths took 1.0% off
  the corpus in four steps, each one byte-identical in the emitted IR.

The tables are asked and never walked, so the order a run reports does not
change.

### 4. Verify

- Emit the IR before and after the change and compare it byte for byte. Two
  binaries, one corpus: `alcy build --emit llvm-ir -o before.ll <package>`.  
  Identical output is the strongest evidence that the change is a lookup and
  not a decision, and it holds for whole corpora.
- `uv run ./tools/perf_compiler.py determinism out/perf/plain300` builds the
  emitted IR at several job counts and repeats and fails when there is more than
  one hash.
- `uv run ./tools/perf_compiler.py ab <corpus> <before> <after>` for the wall
  clock, interleaved and minimum of N; keep one binary per step so each delta is
  attributable.
- The unit suite, the wasm suite, and `uv run ./tools/check.py --no-coverage`.

## What the run is made of

These are the properties of a run that no single change moves, and the
decisions behind them. Each carries the command that re-measures it.

### The shape of the profile

Half of the run is the three modules that describe and pick apart a program -
lowering, parsing, checking - and three fifths once the lexer is counted with
them; a function list on top of that is a subtotal of one of these rows, which
is why the first question about a profile is which row it belongs to. After
the per-run tables landed, no routine but the boundary verifiers holds much
more than 6% of a run, and what remains at the top is the analyzer's name
resolution over the staged standard library (`inject_name`, `lookup_static`).

```bash
uv run ./tools/perf_compiler.py hotspots out/perf/plain300
```

### The startup floor

`alcy check` on a one-module package runs 4.49M instructions, and about 3.1M
of that is not compiler code: 2,863 `__cxa_atexit` registrations made by
LLVM's static constructors, the handlers that unwind them when the process
ends, and the relocation of the image. At 1200 modules the floor is under a
percent of the run, but a small-package pair that moves by a few hundred
thousand instructions is reading the floor and not the change. Small inputs
are a measurement of what happens before `main`; the loop reads the growth
and not the totals.

```bash
uv run ./tools/perf_compiler.py scale --shape plain --sizes 1 300
```

### The boundary verifiers

Three checks run on every package, in the release binary as well as the debug
one: the token stream, the syntax tree, and the IR storage. They read the
artifact and write nothing - a binary whose three calls return early ran a
1200-module corpus in `442.80M` against `479.63M`, `-7.68%`, and emitted
byte-identical IR for all seven shapes, so the checks are the whole of that
delta. Decision 4 makes the call at the boundary the guarantee, and a release
build that skips it changes what the compiler promises: removing them is an
amendment to the boundary-validation decision, not a commit that deletes
three lines.

```bash
uv run ./tools/perf_compiler.py costs out/perf/plain1200 --limit 25
```

### The loader's relocations

Every function pointer and vtable a statically linked library contributes to
a position-independent executable becomes a relocation the loader resolves
before `main` runs: 132,703 of them, 3.2 MB of `.rela.dyn`, 1.59M instructions
in every run. `-no-pie` trades the address-space randomization of the
executable image for that 1.59M - `-35.3%` of a one-module run, `-0.4%` at
1200 - and removes 3.6 MiB of peak RSS with it.
`-Wl,--pack-dyn-relocs=relr` keeps the relocations as 21 KB of bitmaps, but
this host's libc does not export `GLIBC_ABI_DT_RELR`, so the linker refuses
it at start-up. Both are link flags, and the trade belongs to the
distribution rather than to a change made in passing.

### The job count

`--jobs` defaults to half the machine. The frontend is the only spread stage,
so the default costs 4 to 7% of the run's instructions and buys about 3% of
its latency on the corpora long enough for the difference to show; `-j 8` is
worse on both counts, because the slices leave each other too small to pay
for handing them out. The cost is per arena allocation, not contention:
`alloc_from` and `lane_begin` were 1.46M of the 1.51M instructions a `-j 4`
run added. Every number in this document is `-j 1`, which is also the shape
the determinism rule makes byte-identical to the parallel one.

### The formatter's document

`fmt` costs a few percent more than `check` on the same corpus and is linear
on every axis it has. The run splits into the printer that turns the syntax
tree into a layout document, the renderer that gives the document a width,
building the tree, and lexing. A document is a tree of `std::vector<Doc>`
with 56-byte nodes, so a concatenation allocates and a node move copies 56
bytes - that is the shape a constant-factor change here has to act on.

```bash
uv run ./tools/perf_compiler.py scale --subcommand 'fmt --check' --sizes 300 600 1200
```

## The ledger

What the loop has taken, and what it has refused. Each entry names the shape
of the question and the measurement that decided it; a corpus is one
generator command away, and the measurement names the subcommand it ran.

### Taken

| cost | the question it was answering | the fix | measured |
| --- | --- | --- | --- |
| a diagnostic's position | where a finding sits, asked by counting newlines from the first byte, once per finding | `diag::LineIndex` counts a text's line starts once, on the second question, and a question on the same line resumes where the last stopped | 6400 findings on one line: `4.80G` -> `179.7M`, `-96.25%` |
| a finding's suppression | whether a lint-ignore comment stands above, answered by scanning the finding's line and the one above | the context answers once per file; a file whose bytes hold no directive silences nothing. Suppression is the item's `#[allow]` entries now, carried in the AST, so the question is answered from the walk's active entries | part of the `-96.25%` |
| a diagnostic's text | every emission parsed a format string | the renderer writes its fixed text and numbers straight into the buffer | `9.2%` of the same run |
| specialization seeding | which addresses an alloca owns, asked by reading every alloca the package had recorded, once per clone | the rewrite state reads its source's allocas through a register index built once for the phase | `generic1200`: `5.22G` -> `864M`, `-83.4%` |
| per-instruction package lookups | whether a type names a parameter, which module a summary item came from, which entry a closure nominal resolves to, which slice a shape interns as - each answered by walking the package | one per-run table per question; the memory is one byte per type and one word per index entry | `plain1200` `-21.4%`, `generic1200` `-28.8%`, `drop1200` `-28.2%`, `adapt1200` `-22.8%`, `closure1200` `-20.8%`, `arms2` `-77.1%` |
| instantiation requests | which instance a nominal has for these arguments, answered by scanning every instance it minted, once by index and once structurally; which instance a method has for a receiver, answered by scanning the module's whole method table | a `(nominal, digest)` chain for the type, the shape the function instantiation chain already answers through; the receiver bucket the method table already keeps for the method | `inst-w1024`: `254.5M` -> `119.7M`, `-53.0%` |
| copy origins | which declaration an interned copy came from, asked by the destructor walk, the specialization, and the borrow pass at nearly every type decision | a table parallel to the type index, with a sentinel for the types that are their own origin | `generic1200` `-3.81%`, `plain300` `-3.53%` |
| release-build promotion | the dataflow that promotes a slot to registers, whose `resolve` follows register-to-value chains through a hash map: `56%` of a `--release` llvm build's instructions run through it (`5.33G` of `9.51G` on `plain300`) | a design that answers the final value without walking chains; two attempts measured neutral — per-slot filtered walks (`+0.04%`, the cost is the chains, not the scan) and a per-round resolve memo with overwrite invalidation (`+0.04%`, the memo adds a probe on the path it saves) — and path compression in the value map is unsound across the dataflow's rounds, which re-answer earlier entries | measured, not yet taken; needs the value-map redesign |
| direct-backend register allocation | the SSA allocator sized per-block def/use bit maps and the single-def scan by the package's register count: the direct build of `generic300` spent most of `emit-object` on bookkeeping over registers the function never names | the facts, the per-register flags, and the use counts live in tables over the registers the function touches (the one walk the allocator already made fills them); every read and write is re-indexed to local | direct build `63ms` against `181ms`, emit-object `-68%` |
| direct-backend emission formatting | `fmt::vformat_to` was called 181K times in the direct build of `plain1200`, costing `93M` instructions in memcpy from per-call buffer growth | a design that batches the format calls or eliminates them at the emission site is needed; the calls come from the MInst emission path's span and symbol recording | measured, not yet taken |
| prelude injection | which prelude names a module already answers, asked once per module per prelude name, each ask a hash probe of the module's set | the requests the preludes make are collected once, and each module marks the requests its own names answer; the rest become its imports in request order | `generic300` `-4.35%` |
| end sites | which locals can still end at a block exit, answered by walking every local the function minted | the ending-capable locals indexed once per function; a site starts at its mark | `arms-w1024`: `80.5M` -> `36.0M`, `-55.3%` |
| frames around probes | a call frame around one comparison and one call | `[[gnu::always_inline]]` at the cursor tests, the arena appends, and the hot forwarders | `-1.0%` in four steps, byte-identical |
| the expression ladder | ten frames from `parse_range` to `parse_primary`, each calling its child twice | `parse_binary`'s precedence table folds the levels into one loop | `-1.9%`, and `-0.85%` folding the comparisons in |

What the diagnostics walk still does is bounded: a caret inside a rendered
snippet seeks from the snippet's own start, and a snippet is capped at 240
bytes.

### What did not pay

Measured and rejected, so the next attempt starts from a number rather than
from the idea.

- **Gating the keyword lookup on the first byte.** Every identifier is looked
  up among the reserved words, and a 256-entry table saying which first bytes
  can start one looks like a cheaper test than the lookup it guards. It costs
  `+0.43%` on `plain100` (`40.43M` to `40.60M`, three runs each): the
  length switch in front of the table already answers the common case, so the
  pre-test is one more load and one more branch on a path that was going to
  find the answer anyway.

- **A digest in the type instantiation search.** A request for a generic type
  compares its arguments against every instance the nominal has minted, once by
  index and once structurally, which is the shape the function instantiation
  chain had. Storing `args_digest` per instance and skipping both comparisons
  on a mismatch moves `+0.001%` on `plain1200`, `+0.024%` on the `generic`
  shape, and `+0.002%` and `+0.001%` on probes that spell 64 and 128 distinct
  instantiations of one nominal with a twelve-element tuple argument. The list
  behind a nominal stays short, and `types_equal` rejects a candidate after a
  few index comparisons, which is what the digest pays to compute. It paid on
  the function chain because an argument vector there is compared against a
  long list of candidates, not because arguments are expensive to compare.

- **Spreading the borrow check.** Both passes walk the functions in order, and
  the second one only reads what the first wrote, which makes the bodies look
  like free work to hand to threads. On `plain1200` at `-j 4`:
  - a scratch per worker costs `+9.3%` instructions and `+43 MiB` peak, and the
    run is about `10%` slower: the scratch is sized by the package, so every
    worker pays the whole package's setup to check a quarter of it;
  - one scratch shared by the workers, which is sound because a function's
    registers and blocks are its own and so the rows two workers touch are
    disjoint, costs `+1.7%` instructions and `+1 MiB`, and moves the total by
    less than the run-to-run spread: the bodies are a few milliseconds of the
    phase, and the summary sweeps in front of them do not spread.

  Borrow is about `22 ms` of a `138 ms` run at `-j 1` on that corpus, so even a
  perfect spread of the bodies is worth low single-digit percent.

- **Spreading `analyze` and `lower` instead**, where the serial time actually
  is, is not the same move. Both append to the IR as they go, so the type,
  function, and instruction tables would end up ordered by whichever thread
  arrived first, and that order is part of the output. Those phases
  need per-module storage merged in module order, which is a design of its own
  rather than a loop to mark parallel.

- **A root index for the borrow check's moved set.** `check_place_use` reads a
  block state's whole moved set per use, so one function that drops N owned
  bindings pays the square of N: on `inst-w1024` the pass's `check_function`
  holds `23%` of the run. Restructuring the state's joins and kills around a
  root index is a design of its own for a cost realistic corpora never hold -
  the moved set stays at a handful of entries on every shape the generator
  writes, and borrow keeps about 4% of `plain1200` - so it waits for a
  workload that shows it.

- **Sorting the drop-elaboration place table.** Building that table by
  appending every key and deduplicating once with a sort, instead of scanning
  it per event, costs `+0.14%` on `plain1200`: the table holds a few hundred
  places, so the scan it replaces is short, while the sort pays `log n` per key.
  Sizing the same table up front instead removes its growth copies and is worth
  `-0.20%`.

- **Forcing the expression ladder to inline.** `parse_range` down to
  `parse_primary` is ten functions calling each other, each calling its child
  twice, and `[[gnu::always_inline]]` on all ten is worth `-1.9%` on
  `plain1200`: the calls between the levels are what the attribute removes. The
  build pays for it: a level that inlines two copies of the level below makes
  the tower exponential, and the file goes from `5 s` to `228 s` to compile.
  The overhead is real, and `parse_binary`'s precedence table is what removes
  it without the copies: `-1.9%`, for a file that then compiles in `2.7 s`
  instead of `5 s`. The attribute is not. Carrying `||`, `&&` and the
  comparisons in the same table folds the three levels that stood above the bit
  operators into the loop, and is worth `-0.85%`: a level costs more for its
  prologue and its own switch than a step of the loop that reads the table,
  while the comparison that cannot chain stays a flag on its row.

- **Walking the trivia of `Lexer::tokenize` by hand.** Reading `pos_` and
  `bytes_` into locals and keeping the byte in a local index, with a run of
  spaces skipped by its own loop, costs `+0.52%` on `plain1200`: the member
  calls it replaces are already inlined into the same loop, so the inner run
  test is paid for on every token and saved on none. Scanning a line comment
  with `find` instead is worth `-0.21%`, because there the loop it replaces
  does real per-byte work.

- **Reopening a checker scope on the buffer the last one closed.** Handing a
  closed scope's binding buffer to the next scope that opens costs `+0.11%` on
  `plain1200`: it saves the allocation a block's scope would make, but every
  scope then pays a move out of the buffer on close and a move back in on open,
  which costs more than growing a buffer of a few bindings from empty.

- **Walking a scope with `std::views::reverse`.** Reading the scope stack in
  `Lowerer::lookup_local` with an index loop instead of the reverse view, and
  dropping the header that view pulled in, moves `plain1200` by less than the
  run-to-run spread (`+0.0003%` over three interleaved pairs): the view settles
  its bounds once per loop and the iterator reads the same word the index does,
  so the loop that remains has nothing left to remove.

- **Recording the borrow check's predecessors as one flat pair.** `preds` is
  sized for the whole package and written once per function, so a `head`/`len`
  pair over a single array, which zeroes eight bytes per block instead of a
  vector's twenty-four, looks like a free third of that table. Over three
  interleaved pairs on `plain1200` the two binaries land within the spread
  (`+0.001%`): `preds.assign(blocks, {})` costs five instructions per row, and
  building the pair costs a count pass, a prefix sum, a fill pass and a pass
  that puts each row back in order over the same rows, which is the same five
  spent differently. The table is `0.11%`, and the five row tables beside it
  are `0.55%` together. The lever is their size, not their shape: a function
  names a few dozen blocks and the package a hundred thousand, so the sizing
  writes an entry for every block no function in it reads.

- **An index of the columns a line's bytes open.** Measuring a display
  column walks a line once, and an index of the bytes that open a column
  turns the walk into a search, which looks like the cheap half of the
  trade. On `adapt300` the index costs `+0.74%` (`94,252,274` to
  `94,953,066`): the index is built before any line is asked about, and
  on lines walked once the build is the walk again under another name,
  plus the search on top. The form that paid remembers where the
  previous question on the line stopped and resumes from there: nothing
  is built ahead of a question, and a line no finding asks about is
  never read.

- **An A/B between binaries that disagree about frame pointers.** The
  gate's working-tree build and a `perf_symbols` build differ by
  `-g -fno-omit-frame-pointer` versus `-Wl,--strip-all`, and a frame
  pointer costs a call chain a couple of instructions at every call,
  so an experiment measured against the wrong one reads as a
  several-percent regression that is the profiling setup and not the
  change. Three memos - a stored hash in the resolver's name key, a
  missing-static memo in the lookup, a per-clone substitution memo -
  each read `+1.77%` to `+2.65%` that way, and each was an
  improvement (`-0.73%`, `-0.72%`, `-3.23%` on `generic300`) once
  both binaries were built with the same flags. Build the pair from
  one args.gn before believing a delta.

## Tracing

`alcy check --time-trace` (and `build`) records what the compiler's scopes did
and prints the tree under the result line; with `--json` the same events go out
as `traceEvents` for a viewer. A scope whose name already exists as a view - a
module path, an interned name - costs a null check when tracing is off, which
is what makes instrumentation cheap enough to leave in: the question is only
what to name.

- **The category is the phase, the name is the unit.** `frontend`, `analyze`,
  `lower-fn`, `borrow-fn`, `backend`, and `emit-fn` name phases; within one,
  the row names what spent the time: a step (`nominals`, `signatures`,
  `bodies`, `drops`, `discover`, `resolve-target`, `build-tree`,
  `collect-locals`, `resolve-exports`), a module path, or a function. The
  renderer prints a category only where it differs from its parent's and
  collapses every child past the reader's share into one row, so a hundred
  unit rows still read as a summary.
- **Unit granularity, never per instruction.** A traced `plain1200` carries
  about 23k events and costs 0.89G instructions against 0.82G untraced; one
  scope per instruction would cost the run again.
- **A name must be a view.** The name is interned when the scope is
  constructed, and the macro evaluates its argument before that, so a name
  built with `fmt::format` pays even when no profiler is attached. Pass what
  the work already holds.
- **The resident set rides the trace as counters.** The session samples
  `/proc`'s resident count every two milliseconds while the command runs
  and records each reading as a `vm_rss` counter event, so a viewer draws
  the memory a run held over the phases it spent it in. The peak the
  result line prints is the high-water mark the kernel kept; the counters
  are what attribute it.
- **A region spread over threads passes no profiler.** Recording takes a mutex
  per event, so the workers would contend and interleave; they pass null and
  the region keeps one scope on the calling thread. Per-thread recording is
  what would let a spread region be traced.

Reading the tree is the localization step: `signatures` carrying one module
row that is most of the sweep says the sweep is fine and that module is not,
and `resolve-tree` splitting into `build-tree` and `collect-locals` says which
half of the walk to read next.

## Tools

| command | what it does |
| --- | --- |
| `perf_compiler.py corpus --shape plain --modules 300` | writes one corpus under `out/perf/` |
| `perf_compiler.py scale --shape plain --sizes 300 600 1200` | instructions per module, and the growth between sizes |
| `perf_compiler.py series CORPUS...` | instructions and peak RSS per unit across existing corpora, and the growth between neighbours |
| `perf_compiler.py profile A B --binary BIN` | per-module self cost at two sizes, from `perf report` |
| `perf_compiler.py ab CORPUS BEFORE AFTER` | interleaved wall clock, minimum of N, with per-phase totals |
| `perf_compiler.py instructions CORPUS A B` | instruction-count A/B, interleaved, each binary against the first |
| `perf_compiler.py costs CORPUS` | per-function self instructions from callgrind, and the call edges around a symbol |
| `perf_compiler.py hotspots CORPUS` | the same self instructions summed by module, or by function |
| `perf_compiler.py rss --shape plain --sizes 300 1200` | peak RSS per module at several sizes |
| `perf_compiler.py diff BEFORE.cg AFTER.cg` | per-function self cost added between two dumps, largest first |
| `perf_compiler.py callers CORPUS --symbol NAME` | who reaches a symbol, and what runs under it |
| `perf_compiler.py determinism CORPUS` | one emitted-IR hash across job counts and repeats |

All of them take `--binary`, defaulting to `out/build_release/alcy`. The two
that read a callgrind dump take it of the unstripped copy the linker leaves
beside that binary, because a stripped one has no names to attribute.
Generated corpora live under `out/perf/`, which is not tracked.

A figure a commit message carries is one an outside reader can reproduce:
the corpus is one generator command away, and the measurement names the
subcommand it ran.

```text
perf_compiler.py corpus --shape print --modules 1200
perf_compiler.py instructions out/perf/print1200 out/opt/alcy \\
    --subcommand "build --no-cache --backend direct"
```

`tools/check_perf.py` is the gate over these numbers: it builds the
compiler at a base revision and at the working tree, measures both on
corpora the working tree's `perf_compiler.py` generates, and fails when the
working tree retires more per corpus than `tools/check_perf.toml`
allows, or when a shape's per-module cost grows across a size step. The
counts come from callgrind, which needs no performance counters and
reproduces on any runner. It
guards the count, not the decision: a change that trades instructions
for something the trade is worth records its allowance there and
states the reasons beside it.

## Limits

- A profile's percentages are shares of a run. Compare two recordings of
  similar total work: for a four-fold size step, roughly thirty runs of the
  small corpus and eight of the large one, which `profile` does by default.
- The suite runs the phases in a fixed order and reports each phase's total, so
  a phase that nests inside another contributes to both; compare a phase with
  itself across two runs.
- A shared machine is not a measurement instrument. Prefer the instruction
  count, and when timing is unavoidable, alternate the binaries and take the
  minimum rather than the mean.
- A doubling ratio below two is not sub-linearity, and one rising toward
  two is not super-linearity. Work that scales with the input under a
  fixed base moves the total by `(F + 2p·n)/(F + p·n)` over a doubling,
  which rises toward two from below as the base becomes small: the
  formatter's shapes read 1.49 to 1.95 across their doublings while
  their increments double exactly. Increments are the test; linear work
  doubles its increment, and an increment that more than doubles is
  where a term that scales with the square lives.
