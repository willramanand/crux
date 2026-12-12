# Language decision ledger

Review date 2026-12-11. This ledger records the review of cairn `16a3fbaf5`. It does not change the language.
Only the first table records accepted direction. The [matrix](language-decision-matrix.md) compares alternatives.
The [design](language-simplification-design.md) describes proposed behavior, and the
[roadmap](language-simplification-roadmap.md) gives dependencies and acceptance tests. Evidence A1–A8 is indexed
in the [audit](language-simplicity-audit.md).

Keep each LD identifier stable. When the user decides a proposal, record the date, outcome, reason and affected
rows here. Link the implementation and migration entry when they land. Acceptance and implementation are separate
events. Historical D numbers in investigator notes refer to earlier design records and are outside this series.

## Accepted by the user

| ID | Decision | Consequence |
|---|---|---|
| LD-001 | Retire the self-hosted frontend. C++ is the sole supported frontend | L0.4 preserves regression coverage and the historical tag `frontend-cx-final`. Drop L1.2, L2.1, L2.2 and L3.6 |
| LD-002 | Breaking changes are allowed when they serve the design goals | Compare alternatives by simplicity, safety and measured performance. A large migration needs a plan |
| LD-003 | Ship a migration guide and an agent pack | Every breaking language change includes an L11 entry and a fix-it when mechanical. Validate the pack on consumers after the changes land |
| LD-004 | Revisit self-hosting only in the very long term | L-SH waits for a stable specification and completion of L. The tag permits reuse without maintaining two active paths |
| LD-005 | Keep one async HTTP server in std | L5 addresses unused import and link cost. The separate package-boundary question in LD-038 excludes this server |
| LD-006 | Keep this design review documentation-only pending user review | A recommendation, including a proposed rejection, confers no authority to change the specification |

## Proposed conclusions

| ID | Recommendation | Why and how to test it |
|---|---|---|
| LD-007 | Adopt the Complexity and Inference Principle and F1–F8 after review | Apply D §0 to one accepted fix and one rejected feature before L6.7. Inference must stay predictable, local and visible at API boundaries |
| LD-008 | Correct operation Transfer and Share before lifting borrow restrictions | M-01. A non-Transfer parameter prevents handoff even before polling. A non-Transfer local surviving suspension violates an otherwise transferable contract. Test both cases separately |
| LD-009 | Key generic arguments by declaring scope and facts. Grant std privileges only to sealed identities | M-02. Replay the A1 p07 and A3 p01/p02 probes across clean, warm and hydrated checks |
| LD-010 | Treat cancellation as an error exit with deterministic rollback | M-09. Trace every state, including unpolled frames. Reject a live linear value without a cancellation path |
| LD-011 | Record and replay effects before widening reuse | M-10. Measure work and elapsed time separately. Compare clean and incremental results after each effect kind |
| LD-012 | Use conformance statements to assert, remove or unsafely add permitted capability facts | M-03. Prefixes do not extend cleanly to conditional assertions and negative markers. Mandatory public assertions remain open in LD-041 |
| LD-013 | Compute capabilities once per canonical instance with separate rules for each kind of fact | M-21. Preserve verdicts on recursive types and measure the A3 p06 diamond before changing language defaults |
| LD-014 | Allow Transfer of interior-mutable values whose contents can transfer, while withholding structural Share | M-17. First mark every thread-affine type explicitly and prove that `MainThread` still fails handoff |
| LD-015 | Rename the poll context to `task::Cx` and separate its waker | D6.8. The module already identifies the polling domain. `PollCx` repeats that distinction at every use. Migrate signatures and verify that cancellation context stays distinct |
| LD-016 | Keep typed error causes with exact `wraps` and Result adapters | M-12, M-34. A generic allocating `context(msg)` hides storage policy. Check a typed cause through an adapter and `try` |
| LD-017 | Prototype default-borrowable generics with an explicit `Owned` escape bound | M-04, M-05. Gate on the unsafe-container audit, negative escape tests and the borrow-work budget |
| LD-018 | Infer receiver views only inside the package and require explicit external precision | M-06. Changing a callee's internal view must recheck affected callers. Unpublished details stay out of downstream verdicts |
| LD-019 | Use contextual `fn` literals, exit-time `defer`, and explicit stable-place rules | M-08, M-11, M-14. Each has its own roadmap gate. Preserve capture ownership, drop order and cancellation traces |

## Alternatives the review recommends rejecting

These conclusions are proposed. The matrix records benefits as well as safety, runtime and build costs.

| ID | Alternative | Reason and replacement |
|---|---|---|
| LD-020 | Last-use moves throughout a body | M-23. A later edit would change whether a call consumes its argument. Limit elision to a binding that ends at a visible exit |
| LD-021 | Ambient global spawn | M-24. A freestanding caller cannot assume an executor. Use scoped children or an explicit executor |
| LD-022 | Always allocate frames on the heap | M-25. The cost would be implicit even for a leaf. Accept explicit boxing where recursion needs storage |
| LD-023 | Expose `Pin<P>` throughout APIs | M-26. Stable projections still need proof. Track places and mark the few parameters that need pinning |
| LD-024 | Add `\|x\|` alongside `fn(x)` | M-27. Improve contextual typing without introducing a second literal grammar |
| LD-025 | Unrestricted implicit conversions | M-28. Preserve exact conversions and allow the single checked shared reborrow |
| LD-026 | Hash std source text into the compiler ID | M-29. This invalidates unrelated artifacts on comment edits. Track std inputs at the unit boundary |
| LD-027 | Rewrite the entire checker around a query engine now | M-30. First demonstrate complete effect replay and measure the remaining cost. Reconsider with a measured dependency bottleneck |
| LD-028 | Leak private body decisions into public auto-trait verdicts | M-31. A private edit must not silently change whether a downstream task may travel. Check the body against its signature |
| LD-029 | Add general lifetime parameters | M-32. No observed case yet requires their pervasive cost. Keep explicit `from` narrowing and improve origin diagnostics |

## Open for user review

These rows identify what would settle the choice. No implementation should assume an outcome.

| ID | Question | Alternatives and evidence needed |
|---|---|---|
| LD-030 | Keep `gen fn`? | Compare the experimental generator with a manual iterator and the proposed stream lowering after L10.10. Keep it if a shared implementation and real use justify the extra surface |
| LD-031 | Elide `move` on a field returned from by-value `self`? | Compare explicit partial moves against elision. Require identical remaining-field drops with destructors and deferred actions |
| LD-032 | Allow an untyped `let` closure without context? | Prefer a local annotation. Compare first-use inference under reordered and incompatible calls, including diagnostics after an edit |
| LD-033 | Keep the specified error-return traces? | Measure opt-in debug traces against removing the unimplemented promise. Verify no storage, ABI or runtime cost when disabled |
| LD-034 | Introduce let-else? | Recount nested matches after Result adapters. Compare a mandatory diverging else with existing pattern matching and prove identical exit cleanup |
| LD-035 | Make BufWriter linear or flush on drop? | Compare explicit fallible `finish` with best-effort flushing for stdout and files. Test short writes, flush failure and process termination separately |
| LD-036 | Permit repeated `select(&mut a, &mut b)` under P4? | Keep the ban unless a pinned-field rule preserves both addresses and releases the losing borrow through cancellation and repoll |
| LD-037 | Use lending Fn or new AsyncFn kinds? | Compare one closure borrowing its environment across await and one moving it. Test overlapping calls, return type naming and erasure |
| LD-038 | Which policy libraries move out of std? | Compare sqlite/odbc, QUIC/h3, smtp, validation, jobs and log rotation after L5.1b. Require package ownership, license and target coverage. Respect LD-005 |
| LD-039 | Admit borrowed error payloads? | Probe `try`, `wraps`, rethrow and mapping through a temporary. Require provenance diagnostics and no escaping local payload |
| LD-040 | Keep keyword `new` beside `T.new()`? | Compare allocation visibility, allocator choice, fallibility and searchability on existing constructors before unifying spellings |
| LD-041 | Require public Copy and Plain assertions? | Compare current implicit behavior with LC6 on conditional generic exports. Count added assertions and test whether a private field change fails at the declaration |
