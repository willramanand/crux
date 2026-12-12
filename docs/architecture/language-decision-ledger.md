# Language decision ledger

Review date 2026-12-11. This ledger records the review of cairn `16a3fbaf5`. It does not change the language.
The dated sections record exactly what the user approved. The [matrix](language-decision-matrix.md) compares alternatives.
The [design](language-simplification-design.md) describes proposed behavior, and the
[roadmap](language-simplification-roadmap.md) gives dependencies and acceptance tests. Evidence A1–A8 is indexed
in the [audit](language-simplicity-audit.md).

Keep each LD identifier stable. When the user decides a proposal, record the date, outcome, reason and affected
rows here. Link the implementation and migration entry when they land. Acceptance and implementation are separate
events. Historical D numbers in investigator notes refer to earlier design records and are outside this series.

## User decisions on 2026-12-11

| ID | Decision | Consequence |
|---|---|---|
| LD-001 | Retire the self-hosted frontend. C++ is the sole supported frontend | L0.4 preserves regression coverage and the historical tag `frontend-cx-final`. Drop L1.2, L2.1, L2.2 and L3.6 |
| LD-002 | Breaking changes are allowed when they serve the design goals | Compare alternatives by simplicity, safety and measured performance. A large migration needs a plan |
| LD-003 | Ship a migration guide and an agent pack | Every breaking language change includes an L11 entry and a fix-it when mechanical. Validate the pack on consumers after the changes land |
| LD-004 | Revisit self-hosting only in the very long term | L-SH waits for a stable specification and completion of L. The tag permits reuse without maintaining two active paths |
| LD-005 | Keep one async HTTP server in std | L5 addresses unused import and link cost. LD-038 retains this server and the general SQL interfaces and pool |
| LD-006 | Keep this design review documentation-only pending user review | A recommendation, including a proposed rejection, confers no authority to change the specification |

## User decisions on 2026-12-12

**Scope of approval.** Fix soundness first, including unsafe handoff, instance identity, std privilege and
cancellation (LD-008–010). Proceed with narrow shared reborrows at known expected types, return moves
including owned fields (M-07, revised LD-031) and contextual closure typing (the typing part of LD-019).
The four additional decisions below resolve field moves, closure bindings, buffered output and capability
promises. Capture changes and general cleanup syntax remain proposals. This review leaves exact diagnostics
and specification wording to the individual changes.

| ID | Approved direction | Boundary or evidence required |
|---|---|---|
| LD-011 | Record and replay effects before widening reuse | L4.2 must compare clean and warm outputs, diagnostics and requested instances after each effect kind. Measure work and time separately |
| LD-017 | Prototype borrowed generic arguments | L-OWN.5–6 require the LC4a audit, proof that loans cannot escape and no more than 5% additional borrow work on the same workload. This does not approve changing the default |
| LD-018 | Infer receiver views within the package and require written external contracts for greater precision | L-OWN.8 must recheck callers affected by an internal view change and leave downstream verdicts independent of unpublished details |
| LD-030 | Keep generators experimental until streams can share their implementation | Mark `gen fn` experimental in L2.3. At L10.10 compare shared lowering, frame layout and cleanup at every suspension before reconsidering stabilization |
| LD-033 | Offer opt-in debug error-return traces with zero cost when off | Compare disabled builds with a trace-free baseline for generated code, storage and ABI. Exercise propagation with tracing enabled |
| LD-034 | Defer let-else until Result adapters land | After L7.5 count remaining nested matches. Any subsequent proposal must require the else branch to diverge and preserve exit cleanup |
| LD-036 | Keep repeated borrowed `select` restricted | Before relaxing L10.6, prove both address stability and progress across cancellation, loss and repoll. Exercise the losing borrow and a repeatedly ready peer |
| LD-037 | Prototype lending Fn and reject overlapping mutable calls | In L10.10 tie the returned operation to the borrowed environment. Consider separate AsyncFn kinds only if existing bounds cannot express a demonstrated use |
| LD-038 | Keep HTTP and general primitives, including the SQL interface and pool, in std. Move database drivers including SQLite and ODBC, SMTP and policy helpers into first-party packages | L5.7 requires migration and target coverage. Measure QUIC/H3 import and link cost after L5.1b before deciding its placement |
| LD-039 | Defer borrowed error payloads | Require provenance and non-escape proofs across `try`, wrapping, temporaries and async suspension before reconsidering them |
| LD-040 | Keep `new T` for explicit allocation and `T.new()` for a constructor call | L5.4 should document the distinction and flag hidden allocation. A constructor name alone makes no allocation guarantee |

## Proposed details and remaining recommendations

For LD-008–010 and LD-019 the scope paragraph above controls which parts are approved. The mechanisms below
remain proposals unless a dated decision explicitly covers them.

| ID | Recommendation | Why and how to test it |
|---|---|---|
| LD-007 | Adopt the Complexity and Inference Principle and F1–F8 after review | Apply D §0 to one accepted fix and one rejected feature before L6.7. Inference must stay predictable, local and visible at API boundaries |
| LD-008 | Correct operation Transfer and Share before lifting borrow restrictions | M-01. A non-Transfer parameter prevents handoff even before polling. A non-Transfer local surviving suspension violates an otherwise transferable contract. Test both cases separately |
| LD-009 | Key generic arguments by declaring scope and facts. Grant std privileges only to sealed identities | M-02. Replay the A1 p07 and A3 p01/p02 probes across clean, warm and hydrated checks |
| LD-010 | Treat cancellation as an error exit with deterministic rollback | M-09. Trace every state, including unpolled frames. Reject a live linear value without a cancellation path |
| LD-012 | Use conformance statements to assert, remove or unsafely add permitted capability facts | M-03. Prefixes do not extend cleanly to conditional assertions and negative markers. LD-041 settles opt-in public guarantees. Exact syntax remains proposed |
| LD-013 | Compute capabilities once per canonical instance with separate rules for each kind of fact | M-21. Preserve verdicts on recursive types and measure the A3 p06 diamond before changing language defaults |
| LD-014 | Allow Transfer of interior-mutable values whose contents can transfer, while withholding structural Share | M-17. First mark every thread-affine type explicitly and prove that `MainThread` still fails handoff |
| LD-015 | Rename the poll context to `task::Cx` and separate its waker | D6.8. The module already identifies the polling domain. `PollCx` repeats that distinction at every use. Migrate signatures and verify that cancellation context stays distinct |
| LD-016 | Keep typed error causes with exact `wraps` and Result adapters | M-12, M-34. A generic allocating `context(msg)` hides storage policy. Check a typed cause through an adapter and `try` |
| LD-019 | Use contextual `fn` literals, exit-time `defer`, and explicit stable-place rules | M-08, M-11, M-14. Each has its own roadmap gate. Preserve capture ownership, drop order and cancellation traces |

## Alternatives the review recommends rejecting

These conclusions are proposed. The matrix records benefits as well as safety, runtime and build costs.

| ID | Alternative | Reason and replacement |
|---|---|---|
| LD-020 | Last-use moves throughout a body | M-23. A later edit would change whether a call consumes its argument. Limit implicit moves to returned values |
| LD-021 | Ambient global spawn | M-24. A freestanding caller cannot assume an executor. Use scoped children or an explicit executor |
| LD-022 | Always allocate frames on the heap | M-25. The cost would be implicit even for a leaf. Accept explicit boxing where recursion needs storage |
| LD-023 | Expose `Pin<P>` throughout APIs | M-26. Stable projections still need proof. Track places and mark the few parameters that need pinning |
| LD-024 | Add `\|x\|` alongside `fn(x)` | M-27. Improve contextual typing without introducing a second literal grammar |
| LD-025 | Unrestricted implicit conversions | M-28. Preserve exact conversions and allow the single checked shared reborrow |
| LD-026 | Hash std source text into the compiler ID | M-29. This invalidates unrelated artifacts on comment edits. Track std inputs at the unit boundary |
| LD-027 | Rewrite the entire checker around a query engine now | M-30. First demonstrate complete effect replay and measure the remaining cost. Reconsider with a measured dependency bottleneck |
| LD-028 | Leak private body decisions into public auto-trait verdicts | M-31. A private edit must not silently change whether a downstream task may travel. Check the body against its signature |
| LD-029 | Add general lifetime parameters | M-32. No observed case yet requires their pervasive cost. Keep explicit `from` narrowing and improve origin diagnostics |

## Additional user decisions on 2026-12-12

All twelve review choices LD-030 through LD-041 now have a direction. The user selected the following options
after discussing their alternatives. Adoption of these choices leaves the specification unchanged in this review.

| ID | Decision | Acceptance evidence |
|---|---|---|
| LD-031 | Revised 2026-12-12. Allow implicit moves of returned owned bindings and fields, including fields of by-value `self` | L-DX.2 requires the same legality, evaluation count, remaining-field cleanup and deferred-use checks as an explicit move |
| LD-032 | A. Use immediate type context or require typed parameters and infer the expression result | L7.3 diagnoses missing types at the literal, never infers from later uses and never silently defaults the expression to void |
| LD-035 | B. Require linear BufWriter completion with recoverable `finish` or explicit `abort` | D4.6 preserves the unwritten tail after partial writes. No implicit retry on error, cancellation or drop. Durability stays separate |
| LD-041 | C. Check opt-in public Copy and Plain promises. Infer privately, allow conditional generic promises and forbid unsafe overrides | LC6 previews migration before making any incidental capability a public guarantee. Reject an invalid promise at its declaration |

### Options considered

**LD-031 — Return moves, revised 2026-12-12.** The user superseded option A later the same day.
Return position determines where the keyword can be omitted. The ordinary move rules determine
what can transfer. A by-value receiver follows the same rule as a by-value parameter, so
`return self.field;` can replace `return move self.field;` whenever the move is legal.
Other fields keep their cleanup obligations. See [D2.5](language-simplification-design.md#d25-implicit-moves-at-return-l-dx2)
and the [migration guide](../migration/language.md#l-dx2--optional-moves-at-return).
The [implementation](return-moves.md) covers returned places (`72a426174`), owned closure
captures (`e765d4640`) and interface coercions
([`343007053`](https://github.com/willramanand/crux/commit/343007053a73595876c7e6cdb227a694064cc358)).

**Original decision on 2026-12-12 (superseded).** Option A allowed whole bindings and required
explicit field moves because partial cleanup, destructors and deferred reads need special care.
A receiver-only exception would have distinguished otherwise identical parameters.
A search for `^\s*return move self\.\w+;` in Clynx sources found 9 lines in std, 0 in packages and 1 in Vortex,
excluding output and reference trees. This narrow count omits wrapped returns and other formatting.

**LD-032 — Closure bindings.** Use an immediate expected type or locally annotated parameters. For `=>` infer the
result from the expression and diagnose missing context at the literal. Never silently choose void. Inferring
parameters from later calls makes a reordered use change the declaration's meaning. Generic closures could serve
truly polymorphic uses but need their own bounds, instance costs and diagnostics. Test conflicting call sites
in both orders and a closure with a non-void expression body.

**LD-035 — Buffered output.** Use a linear writer with recoverable, fallible completion or explicit
abandonment. Preserve the unwritten tail on a partial write. On failure give the caller control over retry or
abandonment without an implicit retry at destruction. Today `flush()` and `into_inner()` can report errors, but
drop calls `flush()` and ignores errors (`stdlib/std/io/buffered.cx:373,407,511`). This makes ordinary use easy
and can conceal loss or repeat an attempted write. Separate strict and best-effort types make policy explicit
at the price of a second API. Test a writer accepting a prefix and then failing. The observed output must
contain that prefix once. Durability requires a separate storage guarantee even when a flush succeeds.

**LD-041 — Public capability promises.** Use checked, opt-in promises for exported Copy and Plain, with
private derivation left implicit. A failed promise points to the declaration. Current inference can change the
external contract with a private field edit. An API diff in CI catches changes only when the comparison runs,
while requiring explicit assertions even on private types adds noise. Preview migration on generic and concrete
exports, listing current inferred facts separately. Let maintainers select promises so a mechanical rewrite
does not make incidental Plain eligibility a permanent public commitment.
