# Values, Affinity, and Destruction

## Value model

- Every value has a single owner. Assignment, argument passing, and
  `return` move ownership. Accessing a moved-from variable is a
  compile-time error (use-after-move MUST be rejected).
- Values are affine (use at most once): a value without a destructor
  ends at scope exit with no user code running. There is no
  must-consume checking.
- `Copy` is structural and opt-out-free: a type is `Copy` if and only
  if all of its fields are `Copy`. Primitive machine types and
  shared references (`&T`) are `Copy`; exclusive references (`&mut T`)
  are move-only. No syntax exists to declare or suppress `Copy`. A
  declared destructor is the one exception: it makes the type
  move-only, whatever its fields are. `core` declares the intrinsic
  spec `Copy` so a bound can name this property: the witness is the
  structural answer, not an `impl` a package writes. A parameter
  bounded by `Copy` satisfies it in a generic body.
- `Zeroable` is another intrinsic spec in `core`: all-zero bytes spell
  a valid value. The compiler grants it to `bool`, the integer and
  float widths, `char` and `rune`, and no other type. It is what lets
  `Vec::zeros` fill storage with `memset` safely. A refinement that
  proves the property for a user type may widen the set later.

## Movability

- A value is movable unless its type holds an anchor. A
  move is always a bitwise relocation that leaves the old place spent;
  there is no user-defined move, and none is planned.
- `Movable` is derived: a type is movable exactly when every field,
  array element, and variant payload is. No declaration implements or
  refuses it, and the only thing that takes it away is `core`'s
  `Anchor`, a zero-sized value that is itself unmovable. A type holding
  one is unmovable, and so is anything holding that type. The anchor
  marks its holder; it is the address of the value that holds it that
  matters, not an area of its own.
- An unmovable value is built by an initializer that writes it
  directly into its place, read through `&`/`&mut` only, and ended in
  place. A parameter, return, and type argument is `Movable`, so an
  unmovable value stays in the scope that built it, and an aggregate
  holding one stays with it. The placement rules for calls and returns
  are reserved until the first producer of unmovable values lands.

## Destruction

- A type declares a destructor as `fn drop(self: Self)` in an `impl`
  block, returning nothing and taking no other parameter. Any other
  signature under that name is a compile-time error. The name is
  reserved, so a free function called `drop` cannot be used to end a
  value early; call the method instead.
- The destructor consumes the value. Ending a value by value is a move,
  so a value that has already left is never ended twice, whether it was
  passed to a function, returned, or ended explicitly.
- Writing over a place that still owns a value ends that value before
  the new one lands. Writing into a place whose value has already left
  is re-initialization, and ends nothing.
- A view (`str`, a slice, a reference) cannot have a destructor; it
  has nothing to end. Any other type may declare one, and the
  declaration makes it move-only.
- The body owns the receiver while it runs, so ending what the
  receiver still holds is the declaration's job. A field the body
  passes to `drop_in_place` ends where it stands, a field it moves
  into a binding ends with that binding, and a field it leaves alone
  is not ended. A destructor is the one scope the compiler cannot
  prove, because what a body has already ended has no spelling.
- Scope exit runs the destructors of the values that block declared,
  innermost first, and a `return` runs the destructors of everything
  still alive. A destructor that ends a value of a generic type is
  resolved per instantiation; when the type came from a dependency
  whose summary did not carry the destructor's body, ending the value
  is refused rather than skipped.
- A type with no destructor of its own still ends what it holds: the
  compiler ends each destructible struct or tuple field, the live
  variant's destructible fields after a discriminant read, and each
  destructible array element.
- Ends have a stated order: a block's values end in reverse
  declaration order, so the value declared last ends first and a
  borrower's end precedes the end of what it borrows; a `return` takes
  the result first, then ends what is still alive in the same order.
- A struct's or tuple's fields end in declaration order, an enum's
  live payload in declaration order, and an array's elements in index
  order. An array element already moved out is skipped, and a
  conditionally moved element is guarded by its own ownership flag;
  the remaining elements keep their relative index order. A type
  with its own destructor runs it in their place, and
  what its receiver still holds ends from the body, in the order the
  body states. The std's sequences end their elements from
  first to last.
- No spelling ends a value without running its destructor: a value's
  destructor runs at its end, or the program panics and leaves what it
  owned to the process. Deliberately leaking a value has no spelling.
- Discarding a value ends it where it stands: `_ := v` runs the
  destructor, and a bare expression statement whose value is not `()`
  warns and does the same. A wildcard binding in a pattern ends what it
  discards the same way.
- Destructors do not run on the panic path, which aborts (see
  `errors.md`). An `alloc` block whose owning value is lost to a panic
  or a crash is leaked.

## Shadowing

- Shadowing is permitted. Each shadowing declaration introduces a
  fresh binding; the compiler desugars shadowing before name
  resolution, so later analyses only ever see distinct bindings.
- A `:=` declaration MUST bind only names that are new in its scope;
  redeclaring is a compile-time error suggesting `=`.
