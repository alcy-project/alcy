# opt

The release IR passes. `pipeline` calls this module after borrow
checking, on verified lowered storage. It never calls a backend, and a
stage never reaches into another stage's private state.

## Entry point

- `optimize(VerifiedStorage, const OptimizationTable*, Profiler*) ->
  base::Result<VerifiedStorage, VerificationError>`. The result is rebuilt
  through the verifier, so callers keep the same proof type they handed in.

`pipeline` skips this call when the optimize profile is off. No pass
runs and no side table is built on that path.

## The pieces

| File | Role |
| --- | --- |
| `opt.h`, `opt.cc` | The entry point, constant folding with propagation, and dead-instruction elimination. |
| `analyzer.cc`, `analyzer.h` | Orchestrates the fact analyses; stays thin. |
| `analysis_util.h` | Shared value-slot tracing, dominators, and predecessor sets. |
| `inline_plan.cc`, `inline_plan.h` | Decides which heavily called nested-loop functions stay out of line. |
| `table.h` | `OptimizationTable`: advisory facts that travel beside the IR. |
| `features.def`, `features.h`, `features.cc` | The named feature registry. |
| `options.h`, `options.cc` | Resolved feature settings from the CLI and profile. |

## Invariants

- Instruction indexes are stable. Dead instructions become `Opcode::Noop`
  instead of being removed, so source spans and fact keys stay aligned.
- The storage tables are dense and indexed by typed ids. A pass that
  indexes a table globally sizes it once for the package, not once per
  function.
- Facts describe IR that has already been checked. A backend may ignore
  a fact and still emit correct code; the absence of a fact never means
  "false".
- `overlay` is separate from facts: it carries arithmetic checks whose
  removal changes whether the program panics.

## Adding a pass

- A fact that several backends can use belongs in `table.h`. Its analysis
  gets its own `name.cc`/`name.h` pair and is called from `analyzer.cc`;
  do not grow the orchestrator into a second analysis home.
- A semantics-preserving rewrite that every backend should see belongs
  in this module, before emission, so direct backends do not each need
  their own copy.
- Keep the pass function-local where possible; cross-block facts need an
  explicit analysis and a comment saying why they are safe.

## Outside this module

`src/ir` owns the storage and verifier. `src/overlay` owns check sites.
`src/codegen` carries the facts in `EmitRequest`; backends decide which
ones they can use. Unit tests live in `src/tests/opt/`, acceptance cases
in `e2e/cases/`.
