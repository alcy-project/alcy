# alcy/std/collections

The containers with lookup algorithms: `HashMap<K, V>` and
`HashSet<T>`.

## The tables

The standard tables are flat open addressing in groups of eight. The
table hashes the key to pick a group and compares with the sealed
`Eq` to resolve the candidates inside it; a type with a digest but no
equality can be hashed without ever being a key, so `HashMap<K, V>`
and `HashSet<T>` ask for `K: Hash + Eq`.

`Hash` is a sealed spec in `alcy/std/hash`: `fn hash(self: &Self) ->
HashDigest` returns a digest of the value. It declares no equality: a
digest summarizes bytes, and the promise that equal keys hash equal
belongs to the consumer that uses digests to identify slots.
