# Deferred Features (unordered)

Tracked here so decisions stay compatible with one another. Items marked
"not deferred" are in force; the rest are ideas, not language rules.

## Language

- Destructor glue is not deferred. It reaches a struct's or tuple's fields,
  an enum's live
  variant after a discriminant read, and an array's elements in a loop.
  A move out of a type with its own `drop` is refused, except for a field
  of the destructor's own receiver, and `Vec::grow` moves elements rather
  than ending them.
- Moving an element out of an owned array through a runtime index is
  refused: a runtime per-element ownership representation is not yet
  present. A constant index is a path step, so the drop walk skips a
  moved element, guards a conditional one, and re-initializes it on a
  store; this includes a temporary array (`f().a[0]`). The runtime-index
  refusal ends lowering for the refused expression, so a projection
  through the binding taken from it stays silent
  (`err-move-out-of-element`).
- A value carrying a container's buffer loan cannot leave the function
  that owns the container: `fn take() -> Option<String> { mut v :=
  Vec::<String>::new(); v.push(String::from("a")); ret v.pop() }` reports
  `Move of 'v' invalidates an outstanding borrow` and `Returns reference
  to local 'v'`, and binding the answer to a local first reads the same
  way. The scalar-aggregate relaxation keeps the loan for a payload
  carrying a reference, so a `Copy` element survives
  (`ok-borrow-owned-element`) while an owning one keeps reading as
  borrowed from the container (`err-borrow-live-owned` pins the `push`
  conflict). Handing it back needs the region a loan carries rather than
  a fixed range, which the region model records as the work that replaces
  this; `check_borrow_rules.py` tracks the shape
  (`returned/owned-element-returned`).
- Generic structs, generic enums, generic free functions, and generic
  intrinsics are not deferred: they intern per instantiation,
  and `impl<T> Name<T>` methods specialize per instantiation. A generic
  call takes its type arguments from a turbofish or from the argument
  types; inference binds only a parameter a declared parameter type
  pins on its own, so a call whose parameters cannot be recovered that
  way needs the turbofish.
- A loan's extent is a region computed by backward liveness over the
  CFG: a loan is live where a value carrying it is read and wherever a
  successor is live, so sibling branches differ. The place a reborrow
  names is the place the reference points into, not the slot holding
  it, so a reborrow is anchored to the loan it derives from and cannot
  be more exclusive than that loan is. A summary names the place a
  returned reference came from, so a loan into one field does not cover
  the whole argument it was projected from. What is left of the region
  model is the relational part: the outlives constraints between regions
  and the intersection a struct composes by, which today hold because a
  reborrow carries its parent's loans rather than because the relation
  is solved. Region-annotated captures solve it by inference, with no
  written lifetimes.
  Each rule is stated as a case the
  conformance project runs.
- Two handles over one exclusive loan: a closure owning nothing is not
  moved (its captures are borrows), so `h := g` on a closure holding a
  `&mut` capture gives two handles sharing one loan, which
  `exe-closure-capture-mut` expects. Whether both may write through it is
  the borrow checker's question rather than the move walk's.
- Spec bounds on type parameters, `where` clauses, and
  monomorphization beyond today's per-instantiation interning (enums,
  structs, free functions, methods, and spec methods where the impl is
  generic). Declarations, implementations,
  dispatch, and coherence are settled (see `items.md` and
  `grammar.md`); a bound admitting a super-spec's methods resolves
  through the super chain now, and generic super-specs arrive with
  this work.
- The implementing-side manifest key that would let a package outside a
  seal opt in to a project-only spec; seals are one-way until it ships
  (see `modules.md`).
- The owning environment for closures: capturing a non-Copy value
  by value, and a capturing closure escaping the frame that built
  it. Until it lands a capture is a reference or a copied value,
  and a closure that captures borrows its frame. Spec objects;
  higher-ranked region polymorphism beyond struct projection.
- A closure's environment is the closure's own address, so the value is
  self-referential and cannot be moved: a store of the address of a moved
  place is refused, and a closure that owns nothing is declared not moved,
  which is not a property of its type. A `&mut` capture is an exclusive
  loan, and two handles over one loan are what `exe-closure-capture-mut`
  expects. The environment belongs outside the value, or beside the call
  as its own operand.
- `unsafe` methods (receiver or spec methods), unsafe function types
  for callbacks, `union` and volatile access, inline assembly, and an
  erased `void*` spelling. The opt-in, its precondition-carrying
  intrinsics, raw pointers, and `extern "C"` declarations are
  Bootstrap; see `ffi.md`.
- String literal patterns, slice patterns.
- Struct variants for enums; tuple struct declarations.
- `async`, parallel constructs, `union` types, `register` operations.
- Error conversion across types; debug printing.
- `debug_assert`, the `file()`/`line()`/`column()` position
  intrinsics, and a `trap` spelling for a stated unreachable. The
  `asserts` profile key that gates the first is in force (see
  `debug.md`); the primitives that read it are not.
- `HashMap` key ergonomics, the rest: the map is generic over
  `K: Hash + Eq`, `String` hashes through its bytes, and `Entry` fills
  absent keys. `get`, `get_mut`, `contains`, and `remove` borrow the
  key on both containers, but `m[key]` still takes it by value through
  the sealed `Index` spec, and a `Borrow`-like spec that would let a
  `str` query a `String`-keyed map is still wanted. `Hash` and `Eq`
  are sealed, so today's keys are the project's `str`, `String`, and
  integers; a user-defined type needs an explicit
  `[spec] implement = ["Hash", "Eq"]` opt-in before it can be a key.
- A mutator that answers `bool` is discarded by a plain statement with a
  warning: `HashSet::insert`, `HashSet::remove` and `HashMap::insert`
  report what they did, and `a.insert(k)` alone throws the answer away.
  `#[must_use]` on the return, or a spelling that names the discard, is
  the decision; it wants one answer for the whole std rather than a `_`
  at each call site.
- The exponent form's mantissa is exact to fifteen significant digits:
  the fixed form takes every digit from an exact conversion, while the
  exponent form scales the magnitude by a power of ten the table holds
  and each product of that scale rounds, so the sixteenth digit carries
  to within a unit and the seventeenth to within a few ulp (`{:.16f}` of
  `1.4e-323` is exact, `{:.16f}` of `5.1806537865363085e-318` prints
  `5.180653786536308e-318` against `...309`, and `{:.17f}` of `5e-324`
  prints `4.94065645841246504e-324` against `...544`). An exact mantissa
  wants an error-free product carried beside the rounded one, a scaled
  long division; the spec's floor of about sixteen significant digits
  stands meanwhile.
- `f64::parse` rounds correctly only while the digits and the factors of
  five the decimal places and the exponent need fit one `u64`, which
  holds five twenty-seven times: `"0.00000000000000000001"` reads, while
  `"18446744073709551616.0"`, `"56748e22"` and `"1e400"` are refused
  rather than read. Reading them wants the conversion to run over two
  words or more, and the language has no arithmetic wider than `u64`
  (`u128` is deferred). The exponent folds into the numerator or the
  scale as factors of five with the twos riding the binary exponent, so
  `6.02e23` and `3.9577e-16` round once from exact digits, while `1e308`
  and `1e-400` are refused where a two-word numerator and scale would
  read them.
- A `#[test] fn` with a return type, and above all one that returns
  `Result` and fails by yielding a value: a test reports success by
  returning, so an expectation that does not hold has no value to hand
  back and aborts the process instead. A failing test says so by
  panicking today, so an expected failure is spelled as a panic and a
  run cannot tell a test that expected to fail from one that broke. An
  entry with a return type - `Result<(), E>`, the form the entry point
  already takes - would let a run report `Err` in the error's own words
  and let a test keep the error it expects. The language keeps `Result`
  an ordinary `core` enum, so the run would have to read a type it does
  not own, and a package that shadows the name would change what the run
  reads.
- `break` with a value; `main` returning richer types.
- Owning function types beyond parameters and returns: a method's
  `fn(...)` parameter infers from its arguments, a turbofish spells only
  the parameters a declaration writes, and the return position takes its
  witness from the body's first `ret` - free functions and methods alike
  (`ok-own-fn-return`, `exe-own-fn-return`,
  `err-own-fn-return-mismatch`, `err-own-fn-return-missing`,
  `ok-own-fn-turbofish`). A spelling nested inside another type
  (`-> Option<fn(i32) -> i32>`, a struct field) still refuses
  (`err-own-func-type`), and named storage (`struct H { f: fn(...) }`)
  needs generics threaded by hand.
- `pub(...)` restricted visibility; glob imports.
- `f16`, 128-bit integers, posit, and decimal types; `Ascii` and grapheme
  semantics (see `types.md`).
- Interior mutability; mutable statics; `const`-position extensions.
- A reference to a slice is fat, so an option over one carries a
  discriminant (the specification promises no niche there). The data
  pointer's null pattern is still spare: teach the niche a fat null - a
  null pair as the fieldless spell, and the discriminant read through the
  data pointer - and `Option<&[T]>` is two words again.
- The across-thread markers (`Send`/`Sync`), structural and derived
  like `Movable`, land with the first concurrency package that needs
  them. Memory shared outside the process is outside the language's
  types and is a contract each owning package documents per operation.
- Attribute system in full (a general annotation layer, `repr` other than `C`,
  layout precision beyond the C rule and the layout attribute). `#[when]` — the
  item gate on the target's `os`, `arch`, `env`, and `freestanding` — and
  `#[repr(C)]` are not deferred: they ship with the attribute slices. Attributes
  on statements, expressions, and parameters, and feature flags of a package's
  own, are not adopted.

## Compile-time evaluation

- Comp-time `for` over arrays and slices is deferred: their cursors
  hold raw pointers and a comp value has no pointer form. Range
  heads already unroll through the Iterator chain (comp.md).
- An effect or purity system for comp evaluation. The fail-closed
  refusal of intrinsics without a comp form and of external
  declarations is the policy today; a classification system would
  add call-site diagnostics, not a new runtime path.
- Compile-time reflection, read-only: the blocker for the struct flavor
  of input, deriving an argument parser and (de)serialization from a
  declaration. Its record lands with the design, after expansion;
  the floor is read-only and comp-only, with no runtime type information
  and no generative types.

## Toolchain

- The `alcy/std` project is selected per manifest and staged in pieces:
  `[dependencies]` names members or the whole project, the
  closure is required rather than pulled in, and only the selected
  members become prelude facades. What remains is `[modules] export`
  enforcement for standard-library members, cross-package `use`
  between members, and the registry or
  git fetchers that every other owner and project needs — a specifier
  naming a source the compiler cannot fetch is an explicit error, not a
  silent skip.
- Cross-package compilation past the summary: the summary half landed
  (a `[lib]` target's artifact carries its public surface, a dependent
  resolves against it in place of the source, and a generic item crosses
  as its declaration and its checked body); what remains is
  multi-object linking for the runtime's external linkage, and carrying
  spec implementations across the boundary.
- Custom linker, incremental compilation and linking.
- Parallel compilation engine with demand-driven summaries.
- Refinement types over a decidable predicate fragment.

## Backend limits

- The direct-wasm stack budget: recursion deeper than the reserve panics
  with "stack overflow", a per-target limit native does not share and no
  spec states. The frame a statement with a slot or a constant-count
  alloca takes is never returned either, so a function's frame grows with
  the statements it spells, and the reserve it feeds is the sum over the
  whole program rather than its deepest chain.
- The wasip3 target: its world is built on the component model's async
  ABI (streams and futures), so it lands with the language's async, not
  before. The wasip2 target is the ceiling meanwhile.

## Platform surface shelved with the runtime

- `strerror` (mapping an errno to text), directory iteration (readdir),
  and WTF-16 path encoding on Windows: `Path` holds well-formed UTF-16
  there, so an unpaired surrogate from the OS is not representable. The
  errno an operation reports stays a number; nothing interprets it.

## Keywords reserved for the above

`async`, `await`, `union`, `register`,
`where`, `dyn`. The keyword set is frozen in `keywords.md`;
additions require a specification update.
