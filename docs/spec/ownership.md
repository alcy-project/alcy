# Ownership and Regions

## Borrow rules

- `&T` (shared reference): freely duplicable; any number may coexist.
- `&mut T` (exclusive reference): at most one live at a time, and no
  `&T` to the same place may be live while it is.
- An exclusive borrow splits over places that do not overlap: two
  places overlap when they share a root and one's field path is a
  prefix of the other's, so `&mut p.a` and `&mut p.b` may be live
  together, nested disjoint fields likewise, and a call may take both
  as arguments. A borrow of a whole overlaps every borrow inside it,
  and two exclusive borrows of the same place overlap, including the
  same place handed to two parameters of one call. An array element
  is a step of the path the way a field is, so distinct elements
  split and the same element does not. A constant index names its
  element the same way in the function that writes it; a runtime
  index names any element, so it overlaps every element loan.
  Through a call the index is
  not part of the caller's place, so `at_mut` results are loans of
  the receiver whole whatever indexes they read. A reference read
  out of an aggregate field carries that field's origins, not the
  origins held by its sibling fields.
- Both rules are promises the optimizer may use, not only checking
  rules: the pointee of a shared borrow is unchanged for
  the borrow's life, and the pointee of an exclusive borrow is reached
  through no other path, which is what lets a backend mark that
  parameter `noalias`.
- Interior mutability does not exist: no type makes the pointee of a
  shared borrow writable. If one lands, it is a compiler-known wrapper
  whose pointee is exempt from the read-only assumption, and shared
  borrows of the wrapper grant only what its methods offer.
- A raw pointer carries no promise - it may alias - and building a
  reference from one inside `unsafe` accepts the reference's promise.
- A cast of a reference reads the borrow instead of consuming it: the
  reference answers for its place after the cast as before, with the
  loans it carried still live, and the pointer it yields carries no
  promise of its own. A cast of a value of any other type consumes it
  the way any use of an owning value does - a pointer cast out of an
  owner does not keep the owner's drop from running.
- A call's exclusive receiver is a reservation: the borrow
  is taken before the arguments evaluate, reads of the place in that
  window are admitted, and the call itself activates it, where any
  other loan still live on the place conflicts. `v.push(v.len())` and
  `v.push(v[0])` resolve; a view handed in as an argument, or a
  closure that captured the place, still reports.
- A borrow of a temporary names a slot in the frame: `&2`,
  `&(1 + 1)`, and `&format("y")` all read a place. A `Copy` one has
  nothing to end; an owning one becomes an unnamed local the drop walk
  ends at the enclosing block, so the borrow is read and retired once
  and no reference outlives it.
- A reference stored where it outlives its referent is refused: the
  destination's block outlasts the referent's when the referent is a
  local declared at the destination or deeper, or a slot a temporary in
  that block owns. The rule follows the loan rather than the syntax that
  spelled it, so the result of a call names what its argument borrowed,
  an aggregate names what its reference-typed fields name, and an alias
  names what it was copied from. A reference from a parameter, or from a
  call that kept its input to itself, names no place in the body and
  passes.
- A call that writes through a place may leave the values it is handed
  in that place: `Vec::push` takes `&mut Vec<T>` and writes its
  element into the buffer. A value given for a parameter that is
  neither a view nor a reference is therefore compared with every place
  the call can write through, the same way a store into that place
  would be, because the signature does not say what the callee does with
  a value it owns. A view of a temporary, or of a local the writable
  place outlives, is refused at the call. A shared loan promises not to
  write, and a parameter that is itself a view or a reference borrows
  for the call only, so `env.get(name.as_str())` and
  `s.contains(&format("x"))` still read their argument. A type
  parameter is neither, whatever type the instantiation hands it, so an
  element written through `Vec::push` is compared like a value the
  callee owns.
- A non-`Copy` value may move out of an array element when a constant
  index lets the drop walk name that element, including an element of
  a temporary array. The array's end skips the element it no longer
  owns and ends the rest in index order; storing into the element
  re-initializes it. A move through a runtime index is refused. A
  value without a destructor is read out by ordinary copy.
- A reference's promises end at a thread boundary. `&T` and
  `&mut T` say nothing about values crossing threads; the across-thread
  story arrives with the first concurrency package that needs it,
  and it is derived structurally, never asserted by hand. Memory
  shared outside the process is outside the types entirely; the
  package that offers it states its own contract as an opt-in
  operation.
- A non-`Copy` value cannot be moved out of a value whose type declares a
  destructor: the method would run on a value with a hole where the field
  was. A field of the destructor's own receiver is the exception, because
  the body is that method and decides what its receiver still holds
  (see `values.md`).
- A non-`Copy` value cannot be moved out of a reference: reading `*r`
  as a value, taking a field out of the referent, and moving a pattern's
  payload out are all refused. A pattern over a borrowed value reads the
  discriminant in place and binds what it takes behind a reference, so
  `match *e { E::A(s) => s.len(), E::B => 0 }` reads the payload without
  taking it; a `Copy` payload is a `&T` like any other, so a value needs
  the `*` the reference is. The reference one of the
  compiler's own `unsafe` intrinsics hands out - the allocator's
  accessors - names storage the caller owns, so reading through one is
  a move; an ordinary `unsafe` function returns a borrow like any
  other, and the `unsafe` opt-in keeps the move rule for it.
- A closure's capture list declares what its environment holds: a
  bare name by value (a move, or a copy for a Copy type), `&name` as
  a shared borrow, and `&mut name` as an exclusive borrow. The
  borrow lasts while any handle of the closure value is live, and a
  value reached through a capture is borrowed content: it cannot be
  moved out of.
- Safety checking stays independent of general may-alias analysis: the
  promises above are what a function boundary may optimize on, and
  whatever a backend's own alias analysis adds inside a body is its
  business.
- `&mut T` fields are permitted and make the aggregate move-only
  through the structural `Copy` rule (see region composition below).
- A buffer view (`str`, `&[T]`) carries the loan of the buffer it
  reads, so a write that may reallocate or overwrite the buffer
  conflicts while the view is live. Copying the view keeps the loan;
  copying out its length does not, because the length half owns
  nothing.

## Region model

- A region is the set of program points at which a reference is
  required to be valid. Region relations are outlives constraints over
  a partial order; there is no disjunction in the constraint language
  (no user syntax can express region formulas).
- Conditional joins are conjunctions: a reference that may originate
  from either of two inputs is valid only where both inputs are valid
  (`ret ⊆ r_a ∩ r_b`). Callers keep all contributing inputs alive.
- Structs containing `&` fields compose by intersection:
  `Region(S) = ∩ Region(field_i)`. Struct arguments contribute their
  fields' invisible region parameters, expanded automatically.

## Inference strategy

- Intraprocedural inference is classical dataflow over the control-flow
  graph (dense bitsets, post-order fixed-point iteration). Loans are
  invalidated by moves, exclusive borrows, and assignments.
- Interprocedural reasoning is expressed exclusively through function
  summaries (see `summaries.md`). Summaries are computed in bounded
  sweeps over the call graph; exceeding the bound is an internal
  compiler error, never a silent precision loss.
- No lifetime annotations exist in the language. If annotations ever
  become necessary, they MUST take `where`-style outlives-bound form,
  never boolean formulas.
