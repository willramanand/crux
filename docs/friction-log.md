# Friction log

Language / std / tooling pain found while writing real Crux (dogfood std code from R4, self-hosting S, Rhift G).
One entry per pain point. Reviewed at each phase end: each entry -> spec amendment, std addition, roadmap item, or
"won't fix" with reason. Never silent hacks.

Entry format:

```
## <date> <phase/step> <short title>
- Hurt: what was hard / impossible / verbose (code sample, <= 10 lines)
- Workaround: what was done instead
- Proposal: language / std / tool change
- Outcome: (filled at phase-end review) amendment / roadmap / won't fix + why
```

## Entries

## 2026-11-20 M step 2 (manual ch. 07) defer holds its loan to block exit
- Hurt: a deferred call's `&mut` argument is borrowed from the `defer` line until the block ends, so a second
  `defer` on the same place (or a later field write) is E0202:
  `defer bump(&mut counter); defer bump(&mut counter);` -> `E0202: access conflicts with exclusive loan at 13:16`
- Workaround: one `defer` calling a helper that does both steps; no writes to the place after the `defer`.
- Proposal: borrow the deferred arguments at block exit (when the call runs), not at the `defer` statement
  (Zig / Go evaluate-at-defer differs; Crux could snapshot only copy args and re-borrow places at exit).
- Outcome:

## 2026-11-20 M step 2 (manual ch. 09) nested result has no `fails` spelling
- Hurt: `fn inner(): i32 fails A fails B` is E0003 (`expected '{', found 'fails'`); a result inside a result
  needs the internal spelling `Result<i32, A> fails B` (as in `examples/nested-results.cx`), which the manual
  never introduces.
- Workaround: manual shows only one `fails` level; nested cases use `Result<T, E>`.
- Proposal: decide one public spelling (parenthesized `(i32 fails A) fails B`, or document `Result<T, E>` as
  the canonical type name) and amend the spec.
- Outcome:
