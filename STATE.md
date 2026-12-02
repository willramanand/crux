# Crux status

Roadmap: `ROADMAP.md`. Spec: `docs/Crux_Language_Spec.md`. Std bar: `docs/architecture/std-standards.md`.

## Current
- **Focused `R5c` Stdlib Pass + Scalar Math/Ops Helpers Complete (2026-12-02):**
  - **Ops & scalar math (`std::ops`, `std::math`, `AllocRef.clone`)**: `ops::min`/`max`/`clamp`, `Ordering.reverse`/`then`/`then_with`, `Reverse<T>`; sealed `f32`/`f64` `.min`/`.max`/`.lerp`/`.total_compare`/`.is_nan`/`.is_finite`/`.is_infinite` (plus built-in `.clamp`); sealed integer `.min`/`.max`/`.clamp`/`.abs`/`.abs_diff` across all 12 integer types; `AllocRef.clone()`.
  - **Slice algorithms & sort (`std::slice`, `std::slice::sort`)**: `Search`, `rfind`, `position`, `rposition`, `partition_point`, `binary_search(_by, _by_key)`, `is_sorted(_by)`, `compare`, `rotate_left`/`rotate_right`, `iter`/`iter_mut`, `chunks`/`chunks_exact`/`windows`/`chunks_mut`, unstable introsort `sort_unstable(_by, _by_key)`, `select_nth_unstable(_by)`, and stable adaptive merge sort `sort`/`try_sort`/`sort_in`/`try_sort_in`/`sort_by(_in)`/`sort_by_key`.
  - **Collections (`std::collection`)**: `ArrayList` (`with_capacity(_in)`/`try_with_capacity(_in)`, `retain`/`retain_mut`, `dedup(_by, _by_key)`, `drain`, `split_off`, `append`, `resize`, `iter`/`iter_mut`), `Map.get_or`, `Map/Set.with_capacity`, `Deque<T>`, `BinaryHeap<T>` (`ops::Reverse<T>`), and growable `BitSet` (const-generic `InlineList`/`FixedBitSet` await `DF.5`).
- **R10 Runtime Codegen Performance & Fast Release Builds Complete (2026-12-01):** `windows-r10-ab.json` at `0.64–1.02×` Clang `-O2`; `V-006` deferred by user request (`2026-12-01`).

## Next
- Complete `DF.5a`/`DF.5b` const generic parameters before `InlineList<T, N>` / `FixedBitSet<BITS>`, and run `R5c.8` phase-end benchmarks when targeted.

## User Review Pending
- Design calls: `D-P3.*`, `D1104-1125`, `D-GX.*`, `D-P2.*`, `D-R5c.10-20`.
- Policy/debt: `docs/hardening-debt.md` items, slow fast-test relabeling, `crux rename`/`fix` CLI backlog.

## Gotchas
- Main repo has user's uncommitted `examples/overflow.cx` + untracked files: never `git add .`, `commit -a`, `stash`, or `reset`.
- Shared-host gates (`G2/G3/G4/G10`): set `CRUX_LITMUS_MS=60000` and run heavy gates serially.
