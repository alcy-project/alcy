# debug

Internal-invariant toolkit: `CHECK`, `DCHECK`, `DLOG`,
`UNREACHABLE`, and related helpers.

The project builds with `-fno-exceptions` and `-fno-rtti`: no
`try`/`catch`/`throw`, no `dynamic_cast`. Internal compiler
invariant failures use `CHECK()`/`DCHECK()` (or `UNREACHABLE()`
for provably dead branches over verified input); anything
reachable by user input uses explicit error reporting
(`base::Result`, diagnostics) instead.

## CHECK or DCHECK

Both assert an internal invariant; they differ in whether the
assertion survives into release builds. Choose by what happens
if the condition is false there:

- `DCHECK` vanishes in release. Use it when upstream
  verification (a validated type, a checked boundary) already
  rules the condition out, so release code never relies on the
  assertion itself. Its expression must be side-effect free:
  release does not evaluate it.
- `CHECK` is evaluated in every build. Use it when the condition
  is a precondition the following code relies on for safety --
  past the check, a false condition would be undefined behaviour
  or silent corruption -- but nothing upstream proves it.

When in doubt, ask what a release build does with the failure:
if the honest answer is "reads garbage", it was a `CHECK`.

## Input requirements

- `DCHECK`/`UNREACHABLE` must never guard user input: if a test or
  a user can construct the value, it needs a verifier and a
  `Result`, not an assertion.
- `UNREACHABLE` documents *why* the branch is dead (which proof
  rules it out); a bare `UNREACHABLE()` on unvalidated data is a
  bug.
