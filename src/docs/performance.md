# Performance guide

How to find a cost in the compiler, show that it is there, and show that a
change removed it. `tools/perf_compiler.py` runs the measurements; this document
is the loop they are steps in.

Everything here measures the compiler. The execution time of the binary the
compiler emits is a different domain with its own test suite - the program suite
in `benchmarks/suites/program.toml`, driven by `tools/bench_program.py` (see
`benchmarks/README.md`) - and it is the acceptance instrument for a change to
the generated code. Measurement is split into three domains (compiler as a
process, compiler in process, emitted program); CI gates nothing on time, only
on the shape of a run, and an emitter optimization is accepted on the program
suite's figures, not on this document's.

The document keeps two kinds of facts apart. The loop, the shapes, the
patterns, and the ledger of what was tried are kept because a reader needs
them tomorrow; a snapshot of the current profile is not kept at all, because
the tree is the only place it is true and the tools reproduce it from there.
Specific measurement numbers belong in the commit message of the change that
produced them, not in this document.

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
| `chain` | a dependency chain: module i calls module i+1, so the call path is N links long |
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
  - Build the A/B pair from one args.gn: a binary built with `perf_symbols` and
    one built without disagree about frame pointers, and the delta reads as a
    several-percent regression that is the profiling setup and not the change.
  - A build with more than one job interleaves its phases across threads,
    and the interleaving moves the instruction count by more than a
    per-round delta. Measure a build at `-j 1`; a check already runs one
    job by default in this loop.

### 3. Read the code for the shape

A function whose per-module cost rises is asking a question whose answer got
more expensive, so look for the question rather than the instruction. The
patterns below recur across the codebase; the Optimization patterns section
describes each in detail.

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
- The unit test suite, the wasm test suite, and
  `uv run ./tools/check.py --no-coverage`.

## Optimization patterns

These patterns recur across the codebase. They are listed in the order they
tend to appear when reading a profile, with the conditions under which each
applies and the conditions under which it does not. Patterns that appeared only
once or twice in the codebase's history are not listed here: they are recorded
in the ledger below.

### Replace a linear scan or repeated computation with a hash map or memo table

The most frequent pattern. A question is asked per operand, per call site, or
per module, and answered by scanning a list or recomputing a value. The fix is
a hash map or memo table filled where the entry is created, so the answer is
an array read or a single hash probe.

Applies when: the same question is asked more than once for the same key, and
the answer does not change between asks. Does not apply when: each ask is for
a different key (the memo adds a probe and an entry without saving a walk), or
when the answer changes between asks (a stale memo is a correctness bug).

### Replace a per-use switch with a precomputed lookup table

A switch over an enum (opcode, type tag, symbol kind) runs once per instruction
or operand in a hot loop. The fix is a `constexpr std::array` filled by a
generation function, following the `TERMINATORS` pattern in
`src/ir/verifier.cc`.

Applies when: the switch is dense over the enum's range and the result is a
single value per input. Does not apply when: the switch has side effects or
the input range is sparse (a table wastes memory on entries never read).

### Size per-item tables by the items the unit actually touches

A table sized by a global count (all registers in the package, all types in
the storage) is filled and scanned by a pass that only touches a small subset.
The fix is a first-touch compact table: the walk that already visits every item
assigns a local index and fills a table sized by the local count.

Applies when: the pass touches a small subset of the global range, and the
table is read more often than it is written. Does not apply when: the pass
touches most of the global range (the compaction saves nothing and the map
lookup adds cost).

### Batch per-item queries into a single pass

A loop asks the same question of every item in a list, and each ask is
independent. The fix is to iterate the list once, marking or collecting the
answers, so the list is walked once instead of once per asker.

Applies when: the askers and the items are independent, and the answer does not
change between askers. Does not apply when: the answer for one item depends on
the answer for another (the batch would need ordering).

### Build a string directly instead of through a format call

`fmt::format` parses its format string and manages a buffer on every call. For
a fixed pattern with two or three components, building the string with
`append` and `std::to_string` is cheaper and avoids the parse.

Applies when: the format string is fixed and short, and the call is in a hot
loop. Does not apply when: the format string varies or is localized (the parse
cost is amortized over many calls).

### Deduplicate a scan followed by a re-probe

A lookup scans an index, then a registration pass runs, then the index is
probed again. If the registration pass registered nothing, the second probe
answers what the first already answered. The fix is to check the registration
pass's return value and skip the re-probe when it registered nothing.

Applies when: the registration pass's return value distinguishes "registered"
from "did not register", and the index is unchanged when nothing is
registered.

## What the run is made of

These are the properties of a run that no single change moves, and the
decisions behind them. Each carries the command that re-measures it.

### The shape of the profile

Half of the run is the three modules that describe and pick apart a program -
lowering, parsing, checking - and three fifths once the lexer is counted with
them; a function list on top of that is a subtotal of one of these rows, which
is why the first question about a profile is which row it belongs to. After
the per-run tables landed, no routine but the boundary verifiers holds much
more than a few percent of a run, and what remains at the top is the analyzer's
name resolution over the staged standard library.

### The startup floor

`alcy check` on a one-module package spends most of its instructions before
`main`: LLVM's static constructors, their unwind handlers, and the relocation
of the image. At 1200 modules the floor is under a percent of the run, but a
small-package pair that moves by a few hundred thousand instructions is
reading the floor and not the change. Small inputs are a measurement of what
happens before `main`; the loop reads the growth and not the totals.

```bash
uv run ./tools/perf_compiler.py scale --shape plain --sizes 1 300
```

### The boundary verifiers

Three checks run on every package, in the release binary as well as the debug
one: the token stream, the syntax tree, and the IR storage. They read the
artifact and write nothing - a binary whose three calls return early emits
byte-identical IR for every shape, so the checks are the whole of the delta.
Decision 4 makes the call at the boundary the guarantee, and a release build
that skips it changes what the compiler promises: removing them is an
amendment to the boundary-validation decision, not a commit that deletes three
lines.

```bash
uv run ./tools/perf_compiler.py costs out/perf/plain1200 --limit 25
```

### The backend split

A check runs the frontend and stops: parse, analyze, lower, and borrow are
roughly equal, with resolve-target (which parses the files) the largest single
phase. A direct build adds emit-object, which dominates: the backend emitter
is where a direct build spends most of its wall time. A release build with the
llvm backend adds optimize-ir, which dominates: the optimizer is where a
release build spends most of its wall time. The frontend is shared between all
three, so a frontend optimization helps every path; a backend optimization
helps only the path it belongs to.

```bash
uv run ./tools/perf_compiler.py profile out/perf/plain300 out/perf/plain1200 \
  --binary out/opt/exe.unstripped/alcy
```

## The ledger

What the loop has taken, and what it has refused. Each entry names the shape
of the question and the pattern that answered it; a corpus is one generator
command away, and the measurement names the subcommand it ran. Specific
numbers are in the commit messages.

### Taken

| cost | the question it was answering | the pattern |
| --- | --- | --- |
| a diagnostic's position | where a finding sits, asked by counting newlines from the first byte, once per finding | hash map / memo table (LineIndex counts line starts once, resumes from where the last question stopped) |
| a finding's suppression | whether a lint-ignore comment stands above, answered by scanning the finding's line and the one above | hash map / memo table (the context answers once per file; superseded by the `#[allow]` attribute) |
| a diagnostic's text | every emission parsed a format string | direct string construction (the renderer writes fixed text and numbers straight into the buffer) |
| specialization seeding | which addresses an alloca owns, asked by reading every alloca the package had recorded, once per clone | hash map / memo table (a register index built once for the phase) |
| per-instruction package lookups | whether a type names a parameter, which module a summary item came from, which entry a closure nominal resolves to, which slice a shape interns as | precomputed table (one per-run table per question) |
| instantiation requests | which instance a nominal has for these arguments, answered by scanning every instance it minted | hash map / memo table (a `(nominal, digest)` chain) |
| method instantiation | which method instance a receiver type has, answered by scanning the module's whole method table | hash map / memo table (the receiver bucket the method table already keeps) |
| prelude injection | which prelude names a module already answers, asked once per module per prelude name | batch per-item queries (the requests are collected once; each module marks what it answers) |
| end sites | which locals can still end at a block exit, answered by walking every local the function minted | first-touch compact indexing (the ending-capable locals indexed once per function) |
| frames around probes | a call frame around one comparison and one call | direct string construction / inline (`[[gnu::always_inline]]` at the hot call sites) |
| the expression ladder | ten frames from `parse_range` to `parse_primary`, each calling its child twice | direct string construction / inline (`parse_binary`'s precedence table folds the levels into one loop) |
| copy origins | which declaration an interned copy came from, asked at nearly every type decision | first-touch compact indexing (a table parallel to the type index) |
| instruction shape, arity, word count, and markers in the verifier | per-instruction switches over opcode | precomputed table (byte tables parallel to the opcode range) |
| the promotion's chain chase | which value a load reads, asked by chasing a register-to-value map per slot and per fixpoint round | precomputed table (phis by iterated dominance frontier, one rename walk over the dominator tree, register facts in generation-stamped tables) |

### What did not pay

Measured and rejected, so the next attempt starts from a number rather than
from the idea. The numbers are the evidence for the rejection; they were
measured at the commit that recorded them and are reproducible by checking
out that commit.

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

- **A per-slot filter and a resolve memo for the promotion scan.**
  Promotion resolved a load's value by walking a register-to-value map per
  slot and per round, and `plain300` counted it at 56% of a release
  build's instructions (5.33G of 9.51G). Filtering the instruction scan
  per slot costs `+0.04%`, and memoizing the chase per round costs
  `+0.04%` - the memo's own probe replaces the hops it saves, because
  the cost was the chasing, not the scanning; removing the chase did pay.

- **A stored hash in the resolver's name key.** The prelude injection
  asks one key about every module in the package, and each ask hashed
  the name's bytes, so hashing once at construction and storing the
  digest in the key looks like the free half of the trade. It costs
  `+1.85%` on `generic300` over three interleaved pairs: the key grows
  from 24 to 32 bytes, and every set that holds it pays the wider
  entries on build and on probe, which is more than the saved hashing
  returns.

- **A table for the liveness switch over the fixed register effects.**
  `BodyLiveness::use_def` switches over the nine opcodes with fixed
  register effects (calls, division, the string instructions), and a
  table over the opcode range looks like the free half of the trade. It
  costs `+0.65%` on `generic300` over the callgrind pair (`691.1M` to
  `695.6M`): nine of roughly forty-five opcodes carry fixed effects, so
  most instructions reach the switch's default arm, which a jump table
  answers in one compare, while the lookup table is paid on every
  instruction and read by none of them. The switch stays.

- **Reordering `MInst` under the memcpy inline threshold.** A 136-byte
  `MInst` pays a memcpy call per push, and moving the scalar header in
  front of the operand array shrinks the struct to exactly 128 bytes,
  where a copy inlines as vector moves. It costs `+0.31%` on
  `generic300` (`669.6M` to `671.6M`): the copies still do not inline,
  and the header the hot paths read moved behind the operand array's
  stride. The layout stays.

- **A missing-static memo in the lookup.** `lookup_static` re-asks
  `ensure_static_named` on every miss, and a miss walks the module's
  whole item list, so remembering the names a scan did not find looks
  like the free half of the trade. It costs `+2.65%` on `generic300`
  over three interleaved pairs: the walk it saves was one branch for
  most asks - the signature sweep registers the statics before the
  bodies run - and the memo adds a hash probe and a node per miss on
  the path that still pays it.

- **A per-clone substitution memo in the specialization.** A clone's
  operands name the same types their siblings name, so remembering
  what each source type substituted to under the clone's arguments
  looks like the free half of the trade. It costs `+1.77%` on
  `inst-w1024` and moves `generic300` by less than the spread: the
  clone's asks are mostly one per type, so the memo collects a probe
  and an entry per question and answers none twice.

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

- **Splitting the borrow checker's moved sets by root.** `check_place_use`
  scans a block state's whole moved set, so a function with many owned
  bindings costs quadratically, and partitioning the set by place root
  looks like the fix. Measured first: on `plain1200` the borrow check is
  about 4% of a `check` run, and on the synthetic `inst` shape at width
  1024 - the shape that made the quadratic visible - the whole check is
  53 ms with `check_function` at 14% of it. The saving on offer is single
  digits of milliseconds, against a representation change through the
  join, kill, and state-equality operations the diagnostics' provenance
  order rides on. Not taken.

## Tracing

`alcy check --timings` (and `build`) records what the compiler's scopes did
and prints the tree under the result line; `--timings=full` keeps every phase.
`--time-trace=PATH` writes the same events as a Chrome Trace Event Format
document for a viewer. A scope whose name already exists as a view - a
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

Two refusals, both the same idea: a number that would read as a change
but is the setup. A corpus that does not check cleanly measures the
diagnostic path, and a build without `--no-cache` answers from the
corpus's cache — a cache hit costs a fifteenth of a full compile, so
the count collapses and reads as a fix. The runner refuses both and
names the way out (`--no-cache` inside `--subcommand`; a deliberate
cache-hit measurement is a process benchmark for
`tools/bench_compiler.py`). Build measurements already default to
`-j 1`, which the job count note above explains.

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
corpora the working tree's `perf_compiler.py` generates, and warns when
the working tree retires more per corpus than the warn threshold, or
when a shape's per-module cost grows across a size step. Nothing here
fails the run: feature work moves the counts as a matter of course,
and the table is what a reader checks. `--verbose` prints that table;
the default run reports only the final warning counts. The counts come
from callgrind, which needs no performance counters and reproduces on
any runner.
Whoever knowingly adds a regression carries the numbers in the commit.

## Limits

- A profile's percentages are shares of a run. Compare two recordings of
  similar total work: for a four-fold size step, roughly thirty runs of the
  small corpus and eight of the large one, which `profile` does by default.
- The test suite runs the phases in a fixed order and reports each phase's
  total, so a phase that nests inside another contributes to both; compare a
  phase with itself across two runs.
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
