# alcy/std/text

Owned text: `String`, the bytes it holds, and the reads over them.

## String as a container the operators read

`String` implements the sealed `Index` and `IndexMut` pair with
`usize` and `u8`, and compares bytes through the sealed `PartialEq`.
`Eq` comes with it: a string's equality is reflexive, the way byte
equality is. Floats, by contrast, implement only `PartialEq`, because
IEEE equality is not reflexive.

The string's bytes are UTF-8 and stay that way: a `String` is built
from text or from checked bytes, and reads that hand bytes back hand
them back in the same spelling.
