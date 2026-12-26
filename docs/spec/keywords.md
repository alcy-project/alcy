# Keywords and Tokens

Frozen set: the lists below are the keyword set. The `Reserved`
section names the forms read past with a diagnostic, and `deferred.md`
lists what is not implemented yet. An addition to any list requires a
specification update.

## In use

Declarations: `fn`, `struct`, `enum`, `impl`, `static`, `pub`,
`const`, `mut`, `use`

Control flow: `if`, `else`, `loop`, `while`, `for`, `in`, `break`,
`continue`, `ret`, `match`

Paths and casts: `package`, `self`, `Self`, `as`

## Reserved (parsed, rejected with guidance)

`async`, `await`, `union`, `register`,
`where`, `dyn`

A reserved word is read past rather than refused: the diagnostic names it
and parsing continues, so a program using one is a program with an error
in it rather than one that fails to read.

## Contextual

A contextual word lexes as an identifier and is read by spelling in the
position that gives it its meaning; outside that position it is the
name it reads as, and a program may declare one.

The item markers and expression heads: `comp` in item position, in
parameter lists (`fn f(comp n: usize)`), and before `{`, `if`, or `for`
in expression position; `intrinsic` and `spec` in item position; `asm`
before a `(` in expression position. A value named `asm` is called
through a path (`module::asm(x)`), because a bare `asm(` is the inline
assembly expression. `for` in a loop head and in an `impl` header, and
`in` in a `for` head and in an asm operand list, stay keywords in those
positions; `out`, `inout` and `clobber` spell the operands of an asm
expression and are read as ordinary identifiers everywhere else.

The primitive type spellings `i8`, `i16`, `i32`, `i64`, `i128`,
`isize`, `u8`, `u16`, `u32`, `u64`, `u128`, `usize`, `f32`, `f64`,
`bool`, `str`, `char`, `rune` are contextual the same way. In type
position a spelling names the primitive (see `types.md`); everywhere
else it is an ordinary name, so a package may declare a module `u8`
beside it and a path may read `codec::u8::encode`. The spellings are
reserved as *type* names: a struct, an enum, a spec, or a type
parameter cannot carry one, because a declaration under the spelling
would be a type no `u8` in a type position could reach. `f16` is not a
primitive yet: it is an ordinary identifier, and a type position that
reads one reports an unknown name. The deferred widths `i128` and
`u128` parse as the primitives they are named for and report that the
type is not supported yet (`types.md` records both).

## Bootstrap

`comp` (see `comp.md`), `intrinsic` (see `items.md`), and `unsafe` and
`extern` (see `ffi.md`) are the markers the bootstrap path reads.

## Literals, operators, delimiters, comments

Literals: decimal, `0b`/`0o`/`0x` with type suffixes; `"..."`
strings; `'...'` characters (`char` for ASCII, `rune` otherwise,
see `types.md`); `true`, `false`

Operators and delimiters: `+ - * / % **` `& | ^ ~ << >>` and assignment forms;
`:=` (declare), `=` (reassign); `!` `&&` `||` `!=` `>` `<` `>=` `<=`; `->` `=>`
`:` `::` `,` `.` `..` `..=` `..<` (a range end is spelled `..=` or `..<`; bare
`..` names no end, see `types.md`) `(` `)` `{` `}` `[` `]` `?` (error
propagation), `_` (wildcard), `#` (attributes: `#[when(...)]`, `#[layout(...)]`
gates an item on the target; a gate evaluates to a boolean expression over the
`target` descriptor, and the attribute sits on the line above the item. See
`items.md`). `;` separates multiple statements on one line only.

Comments: `//`, `/* */`, `///` (only one doc-comment style exists).
