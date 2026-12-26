# Grammar

The normative grammar lives in [`grammar.ebnf`](grammar.ebnf). This
document keeps what EBNF cannot say: lexical rules, precedence notes,
and the disambiguations. Changing the grammar means changing both
files in the same commit. This grammar covers the language as it
stands; reserved forms are rejected with guidance diagnostics.

## Lexical notes

- A source file is UTF-8 and the bytes must be well-formed: a sequence that is
  not a Unicode scalar value is an error, the file does not compile, and
  the compiler reports the first offending sequences. A UTF-8 byte order
  mark (`EF BB BF`) at the start of the file
  is an encoding signature rather than text, so it is ignored: the file
  is the same program with or without it. The same code point anywhere
  else is an invalid character.
- The Unicode version is 18.0.0. The identifier rule is stated in
  terms of its derived properties.
- An identifier is `XID_Start | "_"` followed by `XID_Continue`, per
  UAX #31, where the properties are the ones of Unicode 18.0.0.
  `XID_Continue` includes U+005F, and a leading `_` is allowed in its
  place. U+200C and U+200D are not identifier characters.
- Identifiers compare after Normalization Form C: identifiers that
  are canonically equivalent name the same entity, whether they are in
  NFC in the source or not. A lone `_` is the wildcard token, never an
  identifier. Identifiers that differ only by normalization form are
  the same identifier; the compiler does not normalize string literals.
- `..`, `..=`, `..<` are single tokens and open a range; either
  endpoint may be absent, and an absent one is unbounded (`1..`,
  `..<3`, `..`). A range that names an end says how it is bound:
  `..=` includes the end endpoint and `..<` excludes it, and those
  two are the only operators that may be followed by an endpoint, so
  a bare `..` before one is an error. A start endpoint is always
  included; no spelling excludes it. A newline after the operator
  terminates the statement, so `n := 0..` is a complete value. After
  an integer literal, `..` starts a range operator, never a float
  fraction (`1..<2` is `1 ..< 2`); `1. < 2` keeps float-then-compare.
- Nesting is bounded at 256 levels, counted on expressions, types,
  blocks, patterns, and items alike. Exceeding it is a diagnostic, not
  an error the program can observe: the parser, the checker, and the
  lowerer all stop descending, each reporting the code of its own
  component. The limit keeps a pathologically nested file from
  exhausting the stack, and it is a language property rather than an
  implementation detail, so every stage applies the same number.
- Newlines are significant: outside brackets, a newline is lexed as
  `;` when the preceding token ends a statement (identifiers,
  literals, `)`, `]`, `}`, the primitive type keywords, `break`,
  `continue`, `ret`) unless the next token continues the construct
  (`else`, `,`, closers, `.`, or end of file). Where the lexer
  cannot prove a statement ended — a closing `>` of a generic type,
  or `!` — the parser takes the newline itself as the separator.
  A line therefore continues only in operator-led, bracket-open, or
  continuation positions, and several statements on one line are
  separated by `;`.
- Block openers stay on their header line: the `{` of a block that
  belongs to a header — `if`, `else`, `while`, `for`, `loop`, `match`,
  `fn`, `impl`, `spec`, `struct`, `enum`, `extern`, `comp`, and
  `unsafe` — MUST NOT start on a following line. A newline
  inside a comment does not move the line. `} else {` stays on one
  line.
- Block comments nest. `///` attaches to the following item.
- Integer literals accept `_` separators between digits. Suffixes
  (`42i32`, `1.5f64`) select the type; unsuffixed integers default
  to `i32`, floats to `f64`.
- An integer literal must fit its type. A suffix or an annotated
  position checks the magnitude (`256u8` and `2147483648i32` are
  errors), and a negated literal may name the signed minimum, one
  past the positive maximum. An unsuffixed literal takes the type the
  position names - a declaration's annotation, a cast's target, the
  operand beside it in a binary expression, the operand of `-`, `~`,
  or `!` - and holds only where the position fits it; the `i32`
  default is what remains unclaimed. A position reaches the operands
  of an arithmetic expression it names, so `x: f32 := 1.5 * 2.0`
  reads both digits at `f32`. The default never re-opens across a
  call: a parameter's expected type pins the literal (inference is
  intraprocedural), and a width a binding settled never travels to a
  call site.
- A float literal may carry an exponent, with or without a fraction:
  `2e9`, `1.5e-3`, `6.02E23`. The exponent needs at least one digit, and
  its sign is optional. Its value is the digits rounded once to the
  literal's type, to the nearest and a tie to even, so the same digits
  at `f32` and at `f64` may name different numbers. An unsuffixed
  float literal takes the type its position names the way an integer
  literal does, and a position of one class does not claim a literal
  of the other: `1.5f32 * 2.0` reads `2.0` at `f32`, while
  `1.5 * 2` and `x: f32 := 1 * 2.0` are mismatches.
- A float literal must stay finite at the type it takes, that of its
  suffix, of the position that claims an unsuffixed one, or the `f64`
  default: `1e40f32` and `1e400` are errors, because past the largest
  finite value the nearest value the type holds is infinity, which the
  digits do not name. A magnitude too small for the type rounds to
  zero, the nearest value it holds there, and stays a literal.
- String escapes: `\n \t \r \\ \" \0 \u{HEX}`. The `\u{...}` value
  must name a Unicode scalar value: `\u{110000}` is past the last one,
  and a surrogate such as `\u{D800}` is not one. Raw bytes in the
  literal follow the same rule: a byte sequence that spells no scalar
  is the same diagnostic as an escape that spells one. A `'x'` literal
  is a `char` for an ASCII scalar and a `rune` for any other scalar;
  a `rune` context takes an ASCII literal too (see `types.md`).
- Longest-match lexing applies throughout.

## Items

An item may be gated on the target: `#[when(EXPR)]` on the line above it
includes the item in the build if `EXPR` is true and drops it otherwise, before
anything resolves a name. The excluded item's names are nothing to the module:
resolution, checking, and emission never see it, and its absence is never
diagnosed. `EXPR` is a boolean expression over the build descriptor —
`target.os`, `target.arch`, `target.env`, `target.width`, `target.freestanding`,
and `testing` — with `==`, `!=`, `&&`, `||`, `!`, and parentheses. `testing` is
true only for `alcy test`. The descriptor's values are the ones the invocation
knows: a name outside its set is a diagnostic with the known set listed, not a
check that quietly answers false. Multiple attributes conjunct, and the
attribute applies to `use`, `static`, `const`, and impl blocks as well as to
functions and types; a method or associated const in an `impl` block may be
gated the same way. `#[when]` is the complete mechanism; there is no `#if` and
no `any`/`not` — parentheses and `!` cover those. It cannot appear on statements
or expressions, and it applies inside `#[when(EXPR)] { ... }` groups too — every
item in a group inherits the gate, and one that fails is never compiled or
executed. A gate that fails on this target drops the item before names are
resolved: its body is parsed (syntax errors are reported), but nothing past
parsing ever sees it. See items.md, "The `when` gate". `#[repr(C)]` is an
FFI-layout marker on a struct (ffi.md, "Layout and statics"); `#[test]` on a
`fn` marks the function a test that `alcy test` gathers (items.md).
`#[allow("rule", reason = "...")]` sets the named lint rules to the allow
level for the item it sits on (items.md, "The `allow` attribute"); like the
gate, it cannot appear on statements or expressions.

Methods take explicit receivers: `self`, `&self`, `&mut self`. `Self` denotes
the implementing type inside `impl` blocks, and the spec's own type inside
`spec` declarations. An omitted return type means `()`; free functions, methods,
and spec methods take type parameters, and a parameter annotated with an integer
type (`N: usize`) is a value parameter. A last parameter written `args: ..`
collects the call's remaining arguments untyped; `args: T..` collects arguments
that must all have type `T`. Only compiler-expanded and `comp` functions declare
one, and an expanded function's declared body never runs. A typed variadic with
no collected arguments needs its type argument spelled explicitly.

A `spec` declares a named capability as method signatures ended by
a newline or a `;`, with no bodies. An `intrinsic spec` is compiler-owned:
no `impl` may name it, and the checker synthesizes witnesses from
the target type's structure; `unsafe` is refused on one, where
nothing could implement it. The `unsafe` before `spec` owes every
implementation the soundness contract the signatures cannot state,
so only `unsafe impl` is accepted, and a spec with an `unsafe`
method owes the same without the keyword - the debt travels the
super chain either way (see types.md, "Unsafe specs"). A spec may
refine another: `spec Eq:
PartialEq` says every implementation of `Eq` also needs an
implementation of `PartialEq` for the same target, the super must
resolve to a spec in scope, and the chain must not cycle. Generic
super-specs are not supported yet. `impl S for T` implements every
declared method for one type; a missing or extra method, or a
signature that differs after substituting the target for `Self`,
is an error where the impl is written. The tree holds at most one
impl of a spec for a type: a second overlapping impl conflicts,
and two in-scope specs providing one method name make a call
ambiguous. A method call tries inherent impls first, then spec
impls whose spec is in scope (declared alongside, imported, or in
the prelude).

An `unsafe fn` declares that calling it is an operation that needs
the opt-in; a `comp fn` declares that calling it happens during
compilation only (see `comp.md`), and the two markers do not
combine yet. An unsafe function's body is not an unsafe context
implicitly, so every operation the opt-in covers names `unsafe { ... }`
where it happens, and the opt-in never suspends region, move, or drop
checking. See `ffi.md`.

An `extern "C" { ... }` block declares bodyless functions whose
names are the symbols the linker resolves. `"C"` is the only
convention accepted, calling a declaration needs `unsafe`, and the
initial ABI is scalars, raw pointers, and `()` as a return; see
`ffi.md`. An `extern "C" fn name(...) { ... }` is a function defined
with the C ABI instead: checked like an ordinary function, callable
from C, and callable from alcy without `unsafe`. A non-generic
definition exports its symbol under the written name; see `ffi.md`.

## Types

`()` is the unit type. `!` is the never type and coerces to any type.
A `struct` or `enum` may have an empty body; both are zero-sized, and
the latter has no values.
Tuple types are structural and concrete (no polymorphism).
A path takes type arguments for generic enums and structs only, and a
closing `>>` splits into two `>` (dangling halves error). A function
type is structural: `(A, B) -> R`, with `()` and `(A)` as its no- and
one-parameter spellings; a bare `(A)` outside the arrow position is
the type it wraps. `fn(A, B) -> R` is the owning spelling of the same
signature: a value that owns its environment, move-only, against the
borrowing view. The owning spelling names the bound
`Fn<(A, B), R>` - the parameters as one tuple - so the same
capability can be written by hand (`F: Fn<(i32,), i32>`), and `fn()`
in a signature is sugar for an anonymous parameter carrying it.
`extern "C" fn(A, B) -> R` is a different type: a bare code pointer a C
caller can invoke, carrying no environment, produced by an
`extern "C" fn` definition or instantiation; it is not a function type
with a convention pasted on, and it does not convert to or from the
closure types.
`*T` and `*mut T` are raw pointers: thin, Copy, and
outside the region system; `**T` lexes as the power token but a type
position reads the pair as two stars. See `ffi.md`.

## Patterns (shared by declarations and `match`)

A `-` binds only to an integer or float literal, so `-1` is one
pattern and `x - 1` never parses as a pattern. The sign is not part of
the literal's spelling; it is recorded separately, so the magnitude
parses identically either way.

A literal pattern may be followed by `..=` or `..<` and another
literal, making a range pattern. Its endpoints must name the same
type, and bare `..` is not a pattern.

Declaration left-hand sides use this grammar with `:=`
(`(c, _) := ...`, `_ := ...`).

## Expressions (lowest to highest precedence)

- `?` binds tighter than all binary operators.
- `?` is a postfix operator, so it may be followed by a field or method
  access: `f()?.x` reads as `(f()?).x`, and so does `v.pop()?.0`.
- `&&` and `||` short-circuit: the right side runs only when the left
  has not decided. `false && x` is `false` and `true || x` is `true`,
  and neither evaluates `x`.
- `%`, `&`, `|`, `^`, `<<`, and `>>` are integer-only; applying one to
  a float is rejected. Floats admit `+ - * /` and the comparisons.
- Unary `*` dereferences a reference into the place it names, and a
  raw pointer into the place it addresses. Assignment through it
  needs a `&mut` reference or a `*mut` pointer, and a raw
  dereference is an operation the opt-in covers (`ffi.md`). `**p`
  lexes as the power token, but a binary `**` needs a left operand,
  so in prefix position the pair is two dereferences.
- A turbofish supplies explicit type arguments to a generic call or
  method call; without one, the parameters bind from the argument
  types. Its position names what it binds: `P::<T>::member` supplies
  the owner's arguments and `P::member::<U>` the member's.
- `P::member(args)` reaches an associated function, one declared with
  no receiver. A method binds its receiver from the value it is called
  on, so a path that names one is an error.
- Array indexing is builtin with panic-on-out-of-bounds semantics;
  indexing a nominal type resolves through the sealed `Index` and
  `IndexMut` specs (see `types.md`).
- `==` and `!=` are builtin over scalars and addresses, and walk a
  tuple or array element-wise when every element is itself builtin
  comparable; over a nominal type they resolve through the sealed
  `PartialEq` spec, with `!=` the negation of `eq` (see `types.md`).
  A float is IEEE: `nan == nan` is false, `nan != nan` is true, and
  every ordering that names a NaN is false.
- Calls to `panic(...)` diverge with type `!`.
- `unsafe { ... }` carries the opt-in for the operations inside and
  evaluates to the block's value; everything inside is checked as
  it was outside. The rule is lexical, so an `unsafe fn` body uses
  a block too, and using an unsafe function in value position is
  refused until unsafe function types land. See `ffi.md`.
- `asm("template", in("r") x, inout("r") e, clobber("r", "memory"))` is an
  inline asm expression; it is only allowed inside an `unsafe` block.
  The first operand is the template; a comma after it is optional, so
  `asm("nop")` needs none. The operand list is comma-separated with an
  optional trailing comma; newlines are not allowed inside it unless a
  comma came first. Registers are arch registers named in double
  quotes; the rest of the syntax is `in`, `out`, `inout`, and
  `clobber`, where `in` is the loop keyword reused in this position and
  `out`, `inout` and `clobber` are contextual in it. See `ffi.md`.
- A closure is an anonymous function: `[captures] (params) -> body`,
  where each parameter is `[mut] (name|_) [: type]` and the body is
  one expression, or a block whose value is its last expression.
  A capture is `name` (by value: a move, or a copy for a Copy
  type), `&name` (shared borrow), or `&mut name` (exclusive
  borrow, requiring a `mut` local); captures name locals - `let`
  bindings, enclosing parameters, and `self`; a bare parameter
  list captures nothing.
  `ret` inside a closure returns from the closure.
- `(` opens a closure when the parens hold a `:` at depth zero or
  the matching `)` is followed by `->`; `[` opens one when a
  bracketed capture list is followed by such a group. Both are
  errors anywhere else, so no valid program reads differently. `)`
  and `->` share a line, as with `fn` return types; the body may
  start on the next line, and a `{` body on the next line continues
  the closure since `->` never ends a statement.
- In statement position `Path {` opens a struct expression. After
  `if`/`while`/`match` conditions, `for` heads, and `else`, `{` always
  opens a block: parenthesize expressions containing struct literals.
  A `for` head additionally never reads a block as a range end, so
  `for i in 0..` takes the open range as its head.
- `match` scrutinees and `if`/`while` conditions never parse a
  struct literal directly (the `{` belongs to the body); this keeps
  `match x {` and `if c {` unambiguous without lookahead. Parentheses
  lift the ban, so `if (Foo { x: 1 }).x > 0` parses.

## Statements and blocks

- A statement ends at a newline or at a `;`, and the two separate
  alike: `;` is the separator between several statements on one
  line, and a trailing or stray `;` is an allowed no-op that carries
  no meaning of its own — discarding a value is spelled `_ := ...`.
  Stray `;` are skipped in item, block, and arm lists; `match` arms
  accept runs of `,` and `;` as separators.
- `x = v` assigns, and so does `x += v` and each of the other compound
  forms the operator set defines. A declaration always spells `:=`.
- `const x := expr` (or `const x: T := expr`) declares a compile-time
  value: the initializer is evaluated during compilation and the
  binding is immutable. `comp` marks parameters and blocks only, so
  `comp x := ...` is a spelling diagnostic pointing at `const`. The
  item forms `const X: T := expr` and `static S: T := expr` spell the
  declaration the same way, and an `=` there is a spelling diagnostic
  pointing at `:=`.
- The left side of an assignment is read as an ordinary expression, and
  whether it names a place is decided after the whole line is read. So
  `g() = 1` is a diagnostic about the place rather than a syntax error,
  which is what lets the diagnostic point at the expression that cannot be
  assigned to. The value is evaluated before the place, so
  `v[i] = v[i] + 1` reads through a shared borrow and only then asks for
  the place's exclusive one; a value that changes the index or the
  container is seen by the place.
- A block's value is its last expression; `{}` evaluates to `()`.
  A function body is not one of the positions that reads a block's
  value: a non-`()` body must diverge, ending every path in `ret` or
  an expression of type `!` (`control.md`). Closure bodies keep the
  positional value.
- `if cond block (else (if | block))?` and `if pattern := expr block
  (else (if | block))?`; `while` mirrors `if` (both accept
  pattern-declarations).
- `match scrutinee "{" (pattern ("if" expr)? "=>" expr ("," | ";")?)* "}"`
- `loop block`, `while cond block`, `for pattern "in" expr block`;
  `break`, `continue` (unlabeled); loops evaluate to `()`. A `comp if`
  or `comp for` marks the branch or unrolling compilation performs; a
  plain `if` inside a comp block or comp fn already evaluates. The `for`
  rule lives in `control.md`.
- `ret expr?` returns early from the enclosing function.
- `use path [as name]` is a statement in any block: the names it
  imports bind from the statement to the end of the enclosing block
  (`modules.md`), and a module the block imports is addressed by its
  name the same way. The item form carries `pub` and item attributes;
  the block form carries neither, and both are refused at the spelling.

## Modules and paths

Module declarations come exclusively from `alcy.toml` `[modules]`.
Files not included in `include` and unreachable from declared modules
warn (see `modules.md`).
