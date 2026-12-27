# alcy/std/core

The language's own vocabulary: `Option`, `Result`, scalars, slices,
strings as views, the parsing of their literals, and the operators the
specs seal. The compiler holds no knowledge of the names here —
`Result` and `Option` are ordinary generic enums a user module may
shadow, and nothing about them is special to the checker.

## Result and Option

`Result` has variants `Ok(T)` and `Err(E)`; `Option` has `Some(T)` and
`None`. Both compose as ordinary algebraic types for region purposes
(field intersection and projection apply unchanged).

Core provides, as ordinary `impl` methods:

- the extraction family (`unwrap_or`, `unwrap_or_else`, `or_panic`,
  `or_panic_with`) — the `unwrap_` names never abort: they always
  produce a value. A name that can abort says so, and no bare
  `unwrap` or `expect` exists;
- the fallback family (`or`, `or_else`);
- the predicates (`is_some`, `is_none`, `is_ok`, `is_err`);
- the closure combinators (`map`, `and_then`, `filter`, `ok_or`).

`?` over these enums is the language's own (`docs/spec/errors.md`).
