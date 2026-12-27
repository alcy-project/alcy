# Roadmap

What Alcy 1.0 means, and nothing else. This list is fixed: an entry is
ticked when it is met, and entries are not added, removed, or reworded
between releases. The number is a compatibility boundary rather than a
feature count; 1.0 is declared when every box is ticked, and not on a
date. The specification in `docs/spec/` says what each entry means;
`docs/spec/deferred.md` records what is not implemented yet.

- [ ] Everything `docs/spec/` states is implemented, and
  `docs/spec/deferred.md` holds only what is explicitly moved past 1.0.
- [ ] Every decision this specification states is implemented or explicitly
  deferred, and none contradicts the code.
- [ ] The project's public surface is described in `docs/spec/`, so the
  record of what is promised lives beside the record of why.
- [ ] A program written against the project needs no `unsafe` outside
  the standard library's own internals.
