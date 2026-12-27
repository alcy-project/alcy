# alcy/std/alloc

Owned storage: `Vec<T>`, the heap it grows on, and the `Box<T>` that
moves a value out of the region checker's way.

## Vec as a container the operators read

`Vec<T>` implements the sealed `Index` and `IndexMut` pair with
`usize` and `T`: `a[i]` resolves the element the index picks, the
implementation chooses the bounds answer, and a miss panics the way
array indexing does. Arrays and slices keep their builtin indexing.

`Vec<T>` compares lengths and then elements through the sealed
`PartialEq`, in turn; the element's capability is the
implementation's `PartialEq` bound, checked at each use, and the body
itself is checked once at its definition: comparing a vector of a
type without `PartialEq` names that use rather than a line inside the
implementation.
