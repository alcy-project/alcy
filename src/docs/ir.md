# IR construction guide

How to build well-formed `ir::Storage` (`src/ir/`). The verifier
(`verify_storage`) is authoritative; this guide explains the conventions it
enforces so frontend code gets them right the first time.

## Type currency

Every type position (`Register::type`, `Operand::type`, `FunctionMeta`,
block parameters, immediates) holds a `TypeIdx`, never a bare tag.

- Primitives: `builder.primitive(TypeTag::I32)`. Tags below `Struct` plus
  `Function` are pre-interned in tag order (O(1), no allocation). In
  constexpr contexts use `primitive_idx(TypeTag::...)` instead.
- Structs: `builder.struct_type(name, fields)` where `fields` is a
  `TypeIdxRange` of already-interned types. Arrays:
  `builder.array_type(element, count)`. Slices:
  `builder.slice_type(element)`. A slice is never a value type on its
  own; `&[T]` is a reference whose pointee is a slice, laid out and
  passed as `{ptr, len}` by value.
- Reuse: `builder.ref_type(idx)` appends a copy of an existing entry
  (needed for field/parameter lists that mention one type twice).
- Const arguments: `builder.const_type(value)` interns a compile-time
  value by value. The node only takes part in generic argument lists
  (`ArrayVec<T, N>`); it is never a value type.

## Operands

Construct operands only through `Operand::from_register`,
`from_function`, `from_block`, `from_immutable`, `from_external_function`,
or `Operand::invalid()`. Never hand-assemble tag and payload: the payload
is an `AutoTaggedUnion`, so a factory-selected tag always matches its data.

- Inspect with `is<T>()`; extract with `as_register()`,
  `as_immutable()`, etc. (checked in debug builds).
- Dispatch on tags with `Operand::TagOf<T>` as switch labels, not on a
  parallel enum.

## Ranges and ordering

Range members (`operands`, `instrs`, `block_params`, function `blocks`,
parameter/field lists) must reference **consecutive** vector entries.

- Use `SeqBuilder<T>` (`OperandSeq`, `InstrSeq`, `BlockSeq`, ...) for every
  range of two or more entries. It records the head on first push and
  verifies contiguity on every push (debug builds).
- Single-entry ranges (`{idx, 1}`) use braced literals directly.
- Blocks with forward references (branch targets) need backpatching: LLVM
  requires the entry block first in vector order, but branch targets must
  exist before the branching instruction references them. Declare the entry
  block empty, build the targets, then fill it with `set_block_instrs` /
  `set_block_params`.
- Every instruction a published storage holds belongs to one block: lowering
  drops the ones no block range covers and renumbers what stays, so an
  `InstructionIdx` names an instruction the program runs. Side tables indexed
  that way stay parallel to the instruction table.

## Verification

Call `verify_storage(storage)` before consuming IR. It returns
`base::Result<void, VerificationError>` covering index bounds, single-definition
of registers (block parameters count as definitions), terminator placement
(last instruction only), callee/branch shapes, call arity, and the
control/memory shapes below. `StorageBuilder::build()` runs it before
returning the `VerifiedStorage` the emitter consumes; the emitter runs
LLVM's own verification on the module it produces.

## Discarded values

An invalid destination register (`RegisterIdx(kInvalidIdx)`) means
"discard": void calls, `Store`, `Drop`, and `Fence` use it, and the emitter
skips value binding for any producer with an invalid `dst`.

## Opcode conventions

| Category                       | Layout                                                                                                                                                                                               |
| ------------------------------ | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `Call`                         | `operands[0]` is the callee (`Function`/`ExternalFunction`, or a `ParametricCallee` the specialization resolves); the rest are arguments, count-checked against the signature.                       |
| `FunctionPointer`              | `operands[0]` names the function (`Function`/`ExternalFunction`, or a `ParametricCallee` resolved by the specialization); the result is the function's code address as a `Func` value. The Alcy convention yields a code-and-null-environment pair, the C convention a bare code pointer. |
| `Br`                           | `operands[0]` is the target block; `operands[1..]` fill its block parameters positionally.                                                                                                           |
| `CondBr`                       | Exactly `[cond(i1), true_block, false_block]`. Targets take no block parameters.                                                                                                                     |
| `Switch`                       | `[value(integer), default_block, (case_imm, case_block)...]`; case values are integer immediates; targets take no block parameters.                                                                  |
| `Ret`                          | One operand, or none for `void` (`CreateRetVoid`).                                                                                                                                                   |
| `Alloca`                       | The allocated element type comes from the destination register's type; the operand is the array size.                                                                                                |
| `Load` / `Store`               | `[ptr]` / `[value, ptr]`; the loaded type comes from the destination register.                                                                                                                       |
| `Memcopy`                      | `[dst_ptr, src_ptr, len(integer)]`, discarded value; bytewise copy. A reference operand promises its pointee's alignment; a bare pointer promises byte alignment only.                               |
| `Memset`                       | `[dst_ptr, byte(u8), len(integer)]`, discarded value; fills `len` bytes at `dst_ptr` with `byte`. The alignment follows the destination's type.                                                      |
| `GetElementPtr`                | `[base_ptr(register), integer index...]`. The element type is recovered from the base pointer's `Alloca` site when there is one, and otherwise from the base pointer's register type.                |
| `ElemOffset`                   | `[base_ptr(register), integer index]`. The destination register carries the element reference, so the borrow checker extends the buffer's place with one element step.                               |
| `ExtractValue` / `InsertValue` | Aggregate first, then integer-immediate indexes (`InsertValue` takes the field value second).                                                                                                        |
| `TypeCast`                     | Determined by source/destination tags: integer resizing by width and signedness, int<->float, float resizing, int<->pointer.                                                                         |
| `FNeg`                         | `[a]`; the destination carries the operand's type, and the result is the operand's sign flip.                                                                                                        |
| `CompValue`                    | `[semantic_index]`; resolves a compile-time value from the side table. Only a synthetic function carries it.                                                                                         |
| `CompStrByte`                  | `[string_value, index]`; the result is the byte at `index` of a compile-time string.                                                                                                                 |
| `CompStrSlice` | `[string_value, start, end]`; the result is a semantic view over the same pooled bytes. |
| `CompVariantTag` | `[semantic_value]`; the result is the enum variant index. |
| `CompField` | `[semantic_value, index]`; reads one field of a semantic aggregate. |
| `CompArrayIndex` | `[semantic_array, index]`; reads one element of a semantic array. |
| `CompMakeVariant` | `[variant, field...]`; assembles an enum from runtime values. |
| `CompStrLen` | `[semantic_string]`; the result is the byte length. |
| `InlineAsm` | `[descriptor, in... / inout values]`; the first operand is the asm descriptor, the rest are the `in`/`inout` values in operand order. The destination carries the single output register's value, or `()` when there is no output. |
| Comparisons                    | Signedness follows the operand type (`I*` signed, `U*` unsigned); floats use ordered predicates; pointers support `Eq`/`Ne` only.                                                                    |
| Atomics                        | `AtomicLoad [ptr]`, `AtomicStore [value, ptr]`, `AtomicRmw [ptr, value]` (operation from `InstructionFlags::rmw_op`), `AtomicCompareExchange [ptr, cmp, new]`, `Fence`. All sequentially consistent. |
| `Move` / `Drop`                | Register alias / ownership marker; no code emitted.                                                                                                                                                  |
| `ParametricDrop`               | `[place]`, discarded value; an end whose destructor only the substitution decides. The specialization rewrites it to the concrete glue call or removes it, and no backend meets one.                 |
| `Select`                       | `[cond, true_value, false_value]`.                                                                                                                                                                   |

`InstructionFlags` carries the per-opcode facts that are not operands:
`rmw_op` for `AtomicRmw` and `inbounds` for `GetElementPtr` and
`ElemOffset` (the address is proved to stay inside the object it
indexes).

Aggregate-typed immediates and `Str`/`Function`-typed lowering are not
supported; struct/array values travel through calls, allocas, and
extract/insert only.
