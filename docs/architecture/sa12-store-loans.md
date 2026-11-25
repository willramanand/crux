# SA.12 Store into `&mut` takes the value's loans

Status: implemented (sa-12). Roadmap: SA.12 (simplicity-audit.md SA.2 #4). Calls: D-C314..D-C317.

## Problem

`memory::replace<ref T>(dest: &mut T, value: T): T from dest` moves bitwise in an unsafe body, so the
borrow checker never sees the store `*dest = value`. DF.3b slice 9 (D775) sealed it by path:
`Function::store_through` (shipped `std.memory.core` `replace` only) made every call the same-loan store
(D758): `value` may carry only loans `*dest` already holds. Two costs:

- A name list in the checker (SA.2 #4): `swap` (`<T>` only, so no borrowed `T` at all) and any user fn of
  the same shape get no such rule; an unsafe-bodied user `fn put<ref T>(d: &mut T, v: T)` is unsound at
  its callers today (nothing accounts for the store).
- Locals cannot take new loans through `replace` (`memory::replace(&mut it, It { rest: &b })` = E0204
  even when `b` outlives `it`), unlike the assignment `it = ...` it stands for.

## Rule (D-C314)

Signature rule, no names. A function whose generic parameter `T` is `ref` and which has a parameter
`d: &mut T` (the referent is exactly `T`) may store into `*d` any `T` it receives: every other parameter
whose type mentions `T` is a store source of `d`. At each call where the argument's referent carries
loans (the instance `T` borrows):

1. Stored loans = per source argument: by value `T` -> the loans it carries; `&T` / `&mut T` -> the
   loans its referent carries (as `from p.field` results do, `borrowed_carried` / parameter carried).
2. `*d` is a caller local place (the `&mut` loan's root is a local, its carried loans known): the place
   takes the stored loans beside its own (weak update: the callee may also not store), and its variant
   facts there become unknown. This is the assignment the call stands for.
3. Otherwise (through a parameter's reference, a global, an unknown referent): the DF.2 same-loan store
   (D758): each stored loan must be one the referent holds at the same position (or a split of it,
   `returned_below`), else E0204.
4. A result typed exactly `T` declared `from d` holds the loans `*d` held before the call (the old value;
   `from d` reads the referent's carried loans, not a reborrow of `d`), as D775 had for `replace`, AND the
   loans this call stores (rule 1): a safe body may `return *d` after the store, so the result can be the
   new value (review r1: the `setget` probe was accepted with a dangling `&b`). A
   plain instance `T` (no loans) gets no result origin.

Deferred calls apply 2 / 3 at registration (position independent, as D775), which is conservative.

Why sound: a generic body cannot construct a `T`; every `T` it can store into `*d` comes from an input
whose type mentions `T`, and the caller accounts for all of them. Checked bodies were already stricter
(the callee same-loan rule rejects `*d = move v`), so for them the rule only adds caller-side loans.

## Shapes (D-C315)

Exact shapes only: a dest is `&mut T`; a source is `T`, `&T` or `&mut T`. A dest whose referent mentions
`T` otherwise (`&mut T?`, `&mut Pair<T>`) or a source that does (`T?`, `Slice<T>`, a parametric struct)
has no position map for `T`'s loans: a call where such a source carries loans and a dest referent
borrows is E0204 ("store shape"), a conservative refusal (no std fn has one; debt row).

## Engine seams (src/borrowing.cpp, src/checker.cpp)

- `crux.hpp`: `Function::store_through` + `Expr::store_through` (bool) -> `store_into` (shared vector of
  `{dest, sources, exact}` per dest parameter) + `store_result` (rule 4); checker computes them from the
  declared signature where `store_through` was set (the `fresh_loan` site), all functions, no names.
- `borrowing.cpp` Call: `replace_borrows` / `replace_stored` -> per-argument stored loan sets for the
  sources, the dest arguments' references; after the arguments (and `reinstate`), `store_call()` runs
  rules 2 / 3 per dest; `replace_store` becomes the rule-3 helper (referent type from the dest
  argument, not the result). Result origin: `replace_borrows` -> `e.store_result &&
  e.type.contains_borrow()`.
- Rule 2 = new `store_into_local()`: rebases the stored references under the place's fields into the
  local's value, erases tags within the prefix, `refresh_presence`, and notes the holder like the
  field assignment path (sparse + dense share it).

## Std uses (D-C317)

- `memory::replace` unchanged (signature now carries the rule).
- `memory::swap<T>` -> `swap<ref T>(a: &mut T, b: &mut T)`: body moves bitwise (`uninit_value` + three
  `copy_nonoverlapping` + `forget`; a raw `read` of a borrowed pointee is E0102, D665). `swap(&mut x,
  &mut y)` of two local views: each takes the other's loans.
- `Cell.replace(self: &Self, value: T)` stays plain-`T` (`Cell<T>` holds no borrows; a borrowed `T` in a
  cell needs invariance through `&`, no `&mut` dest). No special case existed; nothing to retire (D-C316).

## Not built (D-C316, debt)

- Callee relaxation: a generic body storing a source's `T` into `*d` (`*d = move v`, the "generic
  forward" `replace(d, move v)`) stays E0204 (same-loan); bodies of the shape stay unsafe. Sound to lift
  later (caller accounts), needs loan-origin tracking of source parameters.
- Non-exact shapes (D-C315), `&Self` interior stores (Cell of a borrowed `T`).

## Cases (tests/test_compiler.py `test_store_into_mut_param`, `test_replace_ref_t`)

Accept (O0 + O2 = 42, RECHECK + sparse crosscheck): `replace(&mut r, &b)` on a local (new loan, both
live); `swap(&mut x, &mut y)` of two local `&u32`; user unsafe `put<ref T>` then read; plain `T`
(`swap` of `u32`) unchanged; `Holder.take` (`&mut self.it`, null) unchanged.
Reject: local takes `&b` then outlives `b` (E0204 / E0202); `swap` of a local with a shorter-lived one,
then use; through a param `&mut self.it` with a foreign loan (same-loan E0204); user `put` through a
param; deferred; generic forward (E0204, D-C316); non-exact shape (E0204).

## RED plan

Guards shown failing on the merge-base binary (worktree build in C:\repos\tmp\sa12): the user `put<ref T>`
dangling case (old: accepted, unsound) and the `swap<ref T>` accept (old: E0204 "declare `<ref T>`").
Borrow shapes: `borrow_shapes.stores(n)` (n locals repointed through `memory::replace`), in
`borrow_diff.py` shapes tier; `borrow-diff` fast + `CRUX_INTERNAL_SPARSE_CROSSCHECK=1` on the targeted
tests.

## Implementation notes

- checker.cpp: `names_token`, `may_deliver` (strict for dest referents), `store_plan` beside
  `type_mentions_parameter`; plan set for every fn at the `scoped_spawn` site; `store_result` at the
  old `store_through` site (exact dest == `borrow_source`, result the same `T`, no field / extra `from`).
- borrowing.cpp: `replace_store` -> `same_loan_call_store` (referent type from the dest argument);
  new `store_into_local`, `store_source_loans`, `store_call`. Call collects per-argument dest refs
  (`def()`) and source loans while evaluating; `store_call` runs after `reinstate`, before the
  result origin (so `old` keeps the pre-call loans). Rule 2 needs the dest loan in
  `borrowed_carried` (a `&mut *p` raw referent falls to rule 3 -> E0204, as D775).
- RED: `test_store_into_mut_param` fails on the h5-3a2 tip binary (the step's base): swap accept
  E0204 "declare `<ref T>`"; `put dangles` was accepted there (probe, unsound), E0204 now.
  `test_replace_ref_t` "new loan" / "deferred local" now reject by the escape E0204 (local takes
  the loan), not the same-loan message.
- Review r1: `store_call` returns the loans stored into the `T from d` result's dest; the Call result
  origin merges them into the input refs beside the old (pre-call) ones. `test_store_into_mut_param`
  rows `setget returns stored` (E0204, was accepted) + an accept row.
- Std: `swap<ref T>` body bitwise (perf unchanged at O2 by construction; not measured).
