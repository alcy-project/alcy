# The IR format

Alcy's lowered IR has two written forms:

- **text** (`--emit=ir`, `.ir`) is a view for people. It is write-only:
  there is no parser, and nothing reads it back.
- **binary** (`--emit=ir-bc`, `.irb`) is the canonical form. A reader
  rebuilds verified IR from it, and it is the form a build cache or an
  interpreter consumes.

This document is normative for both writers. "MUST"/"MUST NOT" describe
what a writer emits and what a reader accepts; a change to either form
is a change to this document.

## 1. The model both forms carry

Both forms carry one lowered package:

| Piece | Source |
|---|---|
| storage | the `ir::StorageState` tables (functions, blocks, block parameters, instructions, operands, registers, immutables, external functions, types and composites) |
| strings | the `ir::SymbolTable` the storage's `StringPoolId`s resolve in |
| instruction spans | one `diag::Span` per instruction, or none |
| files | a name (and optionally a size and content hash) per `source::FileId` |
| address names | `(register, name, is_param, is_capture)` per allocated place |
| prelude count | how many storage functions are concrete prelude |

Indices are 32-bit and tables are dense; a range is a `(head, size)`
pair of consecutive indices. Text keeps storage indices (`v12`, `b7`),
so a verifier message and a dump name the same row.

## 2. Text form

### 2.1 Lexical rules

- One declaration or instruction per line. `//` starts a comment that
  runs to the end of the line; the first line is
  `// Alcy IR, format 1, pointer width <N>`.
- `vN` names a register (N is its storage index), `bN` a block. Nothing
  else starts with `v` or `b` followed by digits, so no quoting is
  needed.
- `#N` after a name is the storage index of the row being named
  (function, struct, enum, external), written where two rows could
  share a name.
- Strings are printed as Alcy string literals (double quotes, the
  escapes Alcy accepts: `\n`, `\t`, `\\`, `\"`, `\0`, `\xNN`, `\u{…}`).
- Integers print as decimal, signed tags with their two's-complement
  value. Floats print as the shortest round-trippable decimal, with
  `inf`, `-inf`, and `nan` for the non-finite values. A `bool`
  immediate prints as `true` or `false`. A pointer immediate prints as
  `null` or `0x<hex>`.

### 2.2 Preamble

```text
// Alcy IR, format 1, pointer width 64
// prelude: 812 functions

struct Vec<u8>(ptr, u32)          // #12
enum Option<i32> { Some(i32), None }   // #9
extern fn _A1r3sys.5write(i32, ptr, u64)    // #2
```

- One declaration per struct and enum in the storage, in table order,
  each carrying its `#N`. Struct fields are positional: the IR keeps
  declaration order and field types, not field names. Enum variants
  keep their names. Generic arguments print between `<` and `>` after
  the name.
- One `extern fn` line per external function, in table order, with its
  parameter list and return type. `cc=c` is appended when the calling
  convention is not C's.
- The `prelude:` comment appears only when the count is not zero.

### 2.3 Functions

```text
fn add(v1: i32, v2: i32) -> i32 {        // #3 free
b0:
  v0 = v1 + v2                          // main.al:2:9+1
  ret v0
}
```

- The header is `fn <name> (<params>) -> <return> {`, followed by
  `// #<idx>` on the same line: the function's storage index, and the
  kind word (`free`, `assoc`, `method`, `foreign`) when it is not
  `free`. The name is the function's own; `name#idx` is used instead
  when two dumped functions share a name. The parameter list comes from
  the entry block's block parameters, in order, each as `vN: T`. The
  return type is the function's. A `void` return omits `-> T`.
- Function references in instructions print the name; when two dumped
  functions share a name, references print `name#idx` instead.
- A block is `bN:` alone, or `bN (vA: T, vB: T):` when it takes
  parameters; the entry block's parameters are the function header's and
  are not repeated. Blocks print in function order, which is storage
  order.
- Instructions are indented two spaces and print in block order.
- One trailing comment per instruction, in two parts separated by two
  spaces: an `alloca`'s address name when the register has one (`x`,
  `x (param)`, `x (capture)`, both flags joined by a comma), then the
  span as `<file>:<offset>+<length>`. The span part is omitted when the
  instruction has none, and prints `?:<offset>+<length>` when its file
  has no name.

### 2.4 Types

A type prints as one of:

| Storage | Text |
|---|---|
| `Void` | `()` |
| `I1` | `bool` |
| `I8`…`U64`, `F32`, `F64` | the tag's own spelling (`i8`, `u32`, `f64`) |
| `Str` | `str` |
| `Ptr` | `ptr` (the type-erased pointer; the language has no spelling for it) |
| `Ref(T)` | `&T` |
| `MutRef(T)` | `&mut T` |
| `RawPtr(T)` | `*T` |
| `RawMutPtr(T)` | `*mut T` |
| `Slice(T)` | `[T]` |
| `Array(T, N)` | `[T; N]` |
| `Const(v)` | `const v` |
| `Tuple(A, B)` | `(A, B)`, one element `(A,)`, none `()` |
| `Struct` | the declaration's name and generic arguments |
| `Enum` | the declaration's name and generic arguments |
| `Function` | `fn(A, B) -> R`, or `fn() -> R` |
| `Func` | `(A, B) -> R`, or `() -> R`; `extern "C" fn(A, B) -> R` when the convention byte names C |
| `Never` | `!` |
| `Error` | `<error>` (never produced by successful lowering) |
| `void` return | omitted from `->` |

### 2.5 Instructions

`dst` is shown as `vN =` when the instruction defines one. Operators
print with Alcy's spellings; the operand types determine the signedness
and shift flavour the storage records, so the spelling is derivable.
Named values (`@function`, immutables) print inline.

| Opcode | Text |
|---|---|
| `Noop` | `nop` |
| `Alloca` | `v = alloca T` (T is the destination register's type; a size operand other than the immediate `1` prints as `alloca T, <size>`) |
| `Load` | `v = *p` |
| `Store` | `*p = v` |
| `GetElementPtr` | `v = addr(base, i, …)` |
| `ElemOffset` | `v = &base[i]` |
| `ExtractValue` | `v = agg.0.1` |
| `InsertValue` | `v = insert(agg, x, 0, 1)` |
| `Memcopy` | `memcopy(dst, src, len)` |
| `Memset` | `memset(dst, byte, len)` |
| `IntAdd`/`IntSub`/`IntMul` | `a + b`, `a - b`, `a * b` |
| `IntAddWrap`/`IntSubWrap`/`IntMulWrap` | `wrap_add(a, b)`, `wrap_sub(a, b)`, `wrap_mul(a, b)` |
| `IntDiv`/`UintDiv` | `a / b` |
| `IntRem`/`UintRem` | `a % b` |
| `FAdd`/`FSub`/`FMul`/`FDiv` | `a + b`, `a - b`, `a * b`, `a / b` |
| `FNeg` | `-a` |
| `And`/`Or`/`Xor` | `a & b`, `a \| b`, `a ^ b` |
| `ShiftLeft` | `a << b` |
| `ArithmeticShiftRight`/`LogicalShiftRight` | `a >> b` |
| `Not` | `!a` when the value is a `bool`, else `~a` |
| `BitReverse` | `bit_reverse(a)` |
| `Eq`/`Ne`/`Le`/`Lt`/`Ge`/`Gt` | `a == b`, `a != b`, `a <= b`, `a < b`, `a >= b`, `a > b` |
| `TypeCast` | `v as T` |
| `TypeSizeOf`/`TypeAlignOf` | `size_of(T)`, `align_of(T)` |
| `Select` | `v = select(c, a, b)` |
| `Br` | `br bN(v, …)` |
| `CondBr` | `condbr c, bT, bF` |
| `Switch` | `switch v, [i -> bN, …], default bN` |
| `Call` | `v = callee(args)`; `callee(args)` when the value is discarded |
| `FunctionPointer` | `v = fnref(callee)`; materializes a function's code address as a `Func` value. `callee` is a `Function`, an `ExternalFunction`, or a `ParametricCallee` the specialization resolves |
| `Ret` | `ret` or `ret v` |
| `Unreachable` | `unreachable` |
| `AtomicLoad` | `v = atomic.load(p)` |
| `AtomicStore` | `atomic.store(p, v)` |
| `AtomicRmw` | `v = atomic.rmw.<op>(p, v)` with `add`, `sub`, `and`, `or`, `xor`, `xchg` |
| `AtomicCompareExchange` | `v = atomic.cas(p, cmp, new)` |
| `Fence` | `fence` |
| `Move` | `v = move x` |
| `Drop` | `drop x` |
| `Borrow` | `v = &place` or `v = &mut place`, by the destination's type |
| `CompValue` | `v = comp_value(N)`, a value at index `N` of the side table |
| `CompStrByte` | `v = comp_str_byte(s, i)`, byte `i` of a compile-time string |
| `CompStrSlice` | `v = comp_str_slice(s, start, end)`, a view of a compile-time string |
| `CompVariantTag` | `v = comp_variant_tag(x)`, the runtime variant of a semantic enum |
| `CompField` | `v = comp_field(x, i)`, field `i` of a semantic aggregate |
| `CompArrayIndex` | `v = comp_array_index(a, i)`, element `i` of a semantic array |
| `CompMakeVariant` | `v = comp_make_variant(tag, fields...)`, an enum assembled at runtime |
| `CompStrLen` | `v = comp_str_len(s)`, the length of a semantic string |
| `InlineAsm` | `v = inline_asm "template" in("r") v1 inout("r") v2 out("r") v3` + `clobbers("r", "memory")` |

All `Comp*` opcodes are semantic-only: the verifier refuses them in a
published body. Synthetic functions used by comp evaluation are rolled
back before publication, so they never appear in a loaded package.

The opcode names print as `Opcode` followed by its operands, as
`write_text` emits them; the text above describes each operand, not a
source-level spelling.

Operands: a register is `vN`, a block `bN`, an immutable is inline, a
function is its name (or `name#idx`), an external is its name, an
integer immediate inside `ExtractValue`/`InsertValue`/`Switch`/`Alloca`
prints as a bare number.

An `InlineAsm` instruction's first operand is an `InlineAsmIdx` payload
naming a row of the `INLINE_ASMS` table; the remaining operands are the
input values in the order their rows appear in the descriptor's operand
list (`out` rows carry no value). The destination register, when present,
takes the single `out`/`inout` operand's value. The verifier checks the
shapes (one output at most, value operands match the non-`out` rows);
the template text and the register names are not interpreted by the
verifier. The text form prints the descriptor rows and the table before
the body, as `inline asm #N: "template"`.

The arithmetic opcodes carry the language's operations, whose overflow
behavior is the build's: a debug profile lowers them with checks, a
release profile without. The `*Wrap` opcodes are the
program's explicit wrapping forms, so they wrap in every profile; a
compiler-generated step that must wrap says so through them rather
than through a source operator.

## 3. Binary form

### 3.1 Primitives and framing

All integers are little-endian and unsigned unless noted. The file is:

```text
magic           u8[4] = "ALIR"
major           u16
minor           u16
flags           u32      bit 0 must be set (little-endian payload)
width           u32      32 or 64, the pointer width lowering ran with
version_len     u32
version         u8[version_len]   the compiler's version string
section_count   u64
sections        section_count × { kind u32, flags u32 (0), offset u64, size u64 }
payload         sections, each 8-byte aligned, non-overlapping, ascending
footer          u8[16]   XXH3-128 of every byte before it
```

A reader MUST reject a missing or wrong magic, a clear flags bit 0, an
unknown major version, a section that overlaps another, and a mismatch
between the footer and the bytes.

### 3.2 Versioning

- A change to the header, to an existing section's meaning, or to a
  record's layout is a **major** bump.
- A new section kind is a **minor** bump. A reader skips any kind it
  does not know and MUST NOT guess what it contained.
- Kind numbers are never reused for a different meaning; a retired
  section's number stays reserved.
- The `width` and `version` fields are what a cache compares before
  deciding a stored package still applies.

### 3.3 Strings

`STRINGS` is `u32 count` followed by `count` entries of
`u32 length, u8[length]`. Every `StringPoolId` in the storage is
written as the index of its bytes in this table: the referenced pool
strings in ascending pool offset order, then the address names in
address-name order, each name deduplicated by content. A reader interns
the entries in order and remaps every reference; the pool offsets of
the writer are not preserved and MUST NOT be written.

### 3.4 Sections

`count` below is a `u32`. A range is `head u32, size u32`.

**STRINGS** as above.

**TYPES**: `count` × `{ tag u8, pad u8[3], payload u32 }`. `payload`
is the row in the tag's composite table, or 0 for a primitive tag. A
type parameter's payload is the parameter's index instead: a parameter
is not a row in a table.

**STRUCTS**: `{ name u32 (string), fields_head u32, fields_size u32,
params_head u32, params_size u32 }`.

**ARRAYS**: `{ element u32, pad u32, count u64 }`.

**SLICES**: `{ element u32 }`.

**ENUMS**: `{ name u32, variants_head u32, variants_size u32,
params_head u32, params_size u32 }`.

**ENUM_VARIANTS**: `{ name u32, fields_head u32, fields_size u32 }`.

**REFS**: `{ pointee u32 }`.

**TUPLES**: `{ elements_head u32, elements_size u32 }`.

**FUNCS**: `{ ret u32, params_head u32, params_size u32, convention u8 }`.
`convention` is `0` for the Alcy convention (a code word and an
environment word) and `1` for the C convention (the code word alone).
Records are not padded.

**FUNCTIONS**: `{ return_type u32, param_head u32, param_size u32,
name u32, path u32, owner u32, kind u8, inline_kind u8, c_export u8,
pad u8[1], generics_head u32,
generics_size u32, blocks_head u32, blocks_size u32 }`. `owner` is the
`TYPES` row of the nominal an associated function or a method is
declared on, and `U32_MAX` for a free function. `inline_kind` is the
source-level optimization hint: 0 for none, 1 for always, 2 for hint,
3 for never. `c_export` marks an `extern "C" fn` definition whose name
the linker must see unmangled when it is not generic.

**BLOCKS**: `{ instrs_head u32, instrs_size u32, params_head u32,
params_size u32 }`.

**BLOCK_PARAMS**: `{ type u32, reg u32 }`.

**REGISTERS**: `{ type u32, def u32 }` where `def` is `U32_MAX` when the
register has no defining instruction.

**INSTRUCTIONS**: `{ op u8, flags u8, pad u8[2], dst u32, measure u32,
operands_head u32, operands_size u32 }`. `flags` keeps
`InstructionFlags`' bit layout: bits 0–2 `rmw_op`, bit 3 the boolean,
bit 4 `maybe_copy`, bit 5 `end_moved`, bit 6 `subsumes_parts`, bit 7
zero.

**OPERANDS**: `{ tag u8, pad u8[3], payload u32, type u32 }`. `tag` is
the numeric value of `ir::Operand::TAG_OF<T>` for the operand's
alternative; `payload` is the row index in the table that tag names
(zero for `void`).

**IMMUTABLES**: `{ type u32, aux u32, value u64 }`. For a `Str`
immutable, `aux` is the string index and `value` is 0; for every other
tag, `aux` is 0 and `value` is the union's bytes.

**EXTERNALS**: `{ return_type u32, param_head u32, param_size u32,
name u32, path u32, owner u32, kind u8, cc u8, pad u8[2],
generics_head u32, generics_size u32 }`.

**FILES**: `{ name u32, pad u32, hash u8[16] }`, one per file the spans
name, in `FileId` order. `hash` is the file's XXH3-128 content digest,
all zero when the writer did not compute one.

**SPANS**: `count` × `{ file u32, offset u32, length u32 }`, parallel to
the instruction table. `file` is `U32_MAX` for a span with no file.
The section is absent or empty when the package carries no spans.

**ADDR_NAMES**: `count` × `{ reg u32, name u32, flags u8, pad u8[3] }`,
`flags` bit 0 `is_param`, bit 1 `is_capture`.

**PRELUDE**: one `u32`, the package's concrete prelude count. A
parametric body counts through the `PARAMETRIC_FUNCTIONS` section
instead, because no source function stands for one. The section is
absent when the count is zero.

**CONSTS**: `count` × `{ value u64 }`, one row per compile-time value
argument in the type table. The section is absent when there are none.

**IDENTITY**: 16 bytes, the build identity `ir::identity_digest` computes
over the tables above - every file's name and content hash in order, the
pointer width, the format's major and minor numbers, and the version string

- so a cache can compare one digest instead of walking them. A file written
before this kind existed carries none, and a reader answers empty for those.

**SUMMARY**: `count` ×
`{ function u32, type u32, name u32, path u32, symbol u32, owner u32, kind u8, flags u8, reserved u8[2] }`,
the package's public surface for a dependent to resolve against. A row names one
of three things: a function row puts the `FUNCTIONS` row whose signature carries
the item in `function`, a nominal row puts the `TYPES` row it declares in
`type`, and an associated const row puts the `IMMUTABLES` row holding its value
in `function`. The field the kind does not use is `U32_MAX`, so an index is
never read through the table it does not belong to; `U32_MAX` also stands where
the declaration is generic and has no code or type of its own. `name` is the
source name in `STRINGS`; `path` is the module it belongs to, dotted from the
package root; `symbol` is the name the item's code is written under, so a
dependent calls it by what the library's own artifact exports; `owner` is the
type an associated function, method, or const belongs to, `U32_MAX` for a free
function; `kind` is the symbol kind a function row is written as, the nominal a
struct or enum row names, or `Const` for a compile-time value; and `flags` bit 0
says the item needs its body to be used, as a generic declaration does. When a
struct row is present the rows are followed by the field runs:
`u32 group_count`, that many `{ row u32, first u32, count u32 }`,
`u32 name_count`, and that many `{ name u32, flags u8, reserved u8[3] }` entries
whose `name` indexes `STRINGS` and whose bit 0 says the declaration made the
field public. The trailer is present even when no row carries names, so a
payload is either whole or rejected. The section is written for a library target
and absent otherwise, and a reader answers empty for a file that carries none.

**PARAMETRIC_CALLEES**: `count` × `{ kind u8, pad u8[3], function u32,
spec u32, method u32, args_head u32, args_size u32 }`, the callees a
parametric body cannot name. A `Generic` row puts
the generic item's parametric function in `function`; a `Dispatch` row
puts the spec's `TYPES` row in `spec` and the method's name in `method`.
`args` is the type-argument range the definition-site check resolved, and
the field the kind does not use is `U32_MAX`. Absent means none.

**PARAMETRIC_FUNCTIONS**: `count` × `function u32`, the functions emitted
once in their parametric form; the specialization pass clones them per
instantiation and no backend receives them. Absent means none.

**PRELUDE_SPECIALIZATIONS**: `count` × `function u32`, the
specializations of staged items a build lowered; a reported count
excludes them. Absent means none.

**SYNTHETIC_FUNCTIONS**: `count` × `function u32`, the bodies the
specialization pass synthesized (`drop$`, `display$`); a reported count
excludes them. Absent means none.

**TYPE_TRAITS**: `u32 needs_drop_size, u8[needs_drop_size], u32
not_movable_size, u8[not_movable_size]`, one byte per type of the
storage's type table: whether ending a value of the type runs code, and
whether one is never moved. A dependent's merge copies the
entries its carried types reached, so a destructor or an anchor the
writer measured crosses with them. Absent means the writer measured
neither.

**INLINE_ASM_OPERANDS**: `u32 count`, then `count` × `{ kind u8, pad
u8[3], reg u32 }`. `kind` is 0 for `in`, 1 for `out`, 2 for `inout`;
`reg` is the register name in `STRINGS`.

**INLINE_ASM_CLOBBERS**: `u32 count`, then `count` × `{ name u32 }`,
each a `STRINGS` index: a register name, or `memory` for the memory
clobber.

**INLINE_ASMS**: `u32 count`, then `count` × `{ templ u32, op_head u32,
op_size u32, cl_head u32, cl_size u32 }`. `templ` is the template in
`STRINGS`; the two ranges name the operand and clobber rows this site
names. Absent means none.

**FUNC_SPANS**: `count` × `{ file u32, offset u32, length u32 }`,
parallel to the function table, naming where each function was
declared. The section is absent when no function carries a span.

**DEBUG_VARS**: `count` × `{ reg u32, type u32, name u32, file u32,
offset u32, length u32, flags u8, pad u8[3] }`, one row per named
local a debugger can show; `name` is a `STRINGS` index and `flags`
bit 0 is `is_param`. Absent means none were recorded.

**STRUCT_FIELD_NAMES**: `u32 struct_count`, then per struct a `u32`
name count and that many `STRINGS` indexes: each struct type's field
names in declaration order. Absent means no struct carries names.

**DEBUG_VARS** rows carry a scope column from minor 6 on: a `u32`
index into `DEBUG_SCOPES`, `U32_MAX` naming the function scope.

**DEBUG_SCOPES**: `count` × `{ function u32, parent u32, file u32,
offset u32, length u32, line u32, column u32 }`, one row per lexical
scope a debugger can name: the function whose body opened it, its
parent scope (`U32_MAX` names the function scope itself), and the
block's source place as a span plus the 1-based line and column its
DIE hangs at. Absent means no scope was recorded.

### 3.5 Reading

A reader MUST build a `StorageState`, re-intern `STRINGS`, remap every
string reference, and return only what `StorageBuilder::build()`
verifies. Truncation, an out-of-range index, a range that leaves its
table, a wrong section size, a span count that is neither zero nor the
instruction count, and a duplicate register definition are errors, and
no partially built storage is handed out.

## 4. Determinism

The same package MUST serialize to the same bytes, and the same package
MUST dump to the same text: tables in index order, declarations in
table order, sections in ascending kind order, strings in pool offset
order, padding zeroed, and no dependence on pointer values or on any
unordered container's iteration order.
