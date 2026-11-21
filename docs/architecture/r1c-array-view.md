# Array/view completion (R1c)

Condensed at D4 (docs-consolidation.md): R1c done (0.3.10). Full original text (approach per feature, file map,
steps, verification, risks, bump plan, R3 merge checklist, phase implementation notes):
`docs/archive/design/r1c-array-view.md`. Language rules now live in the spec (`docs/Crux_Language_Spec.md` §5, §10).

## Problem

R1 shipped `T[N]` (literal N only), `[a, b]`, `Slice<T>`, `.len()`. Amendment adds: `[v; N]`, constant-expression
lengths, `SliceMut<T>`, `x.slice(s, e)`, transparent `type` aliases, plus three audit items: per-code panic text,
float-cast truncate-then-check, `while (true)` divergence. Today all new syntax = E0901/E0003:
`parser.cpp:341` (length = literal|path), `checker.cpp:110-116` (path lengths E0901), `parser.cpp:400-402`
(SliceMut E0901), `parser.cpp:1027` (`type` item E0901), `parser.cpp:596-608` (no `;` form).
Float rule inverted today: `source.cpp:451-460` + `llvm_backend.cpp:308-324` trap `255.5 as u8`, `-0.5 as u8`.
`checker.cpp:1873-1889` never says a loop diverges -> E0108 at `:1945`.

## Decisions

## Security review point

Steps 5 + 9 (untrusted source): alias depth / name-size E0002; `fold_length` checked u64 arithmetic, recursion bounded
by parser nesting guard (256); repeat N <= 2^31 and value <= 1 MiB (`storage_layout`), IR O(1) in N; slice guards
compare unsigned before subtracting. Each mitigation tested.

## Calls (lead accepted planner defaults; user may overrule)

1. Array place `a.slice()` -> Slice; SliceMut only when expected and place mutable. View operands keep mutability;
   Slice expectation turns SliceMut into shared reborrow.
2. Statically bad slice range on fixed array -> E0501 (matches constant index); else P0006.
3. `[v; 0]` still evaluates `v` once.
4. Lengths accept consts of any integer type; every operand/intermediate in `[0, 2^64)`; locals never.
5. Diagnostics show `Alias (= canonical)` top level only. `pub type X = Private` allowed until R4 (audit #10 checks
   through aliases). Methods/destructors via alias -> E0111.
6. Only literal `while (true)` diverges; `for (;;)` not (spec silent).
7. Panic path relative to module root, `/` separators; other packages `<package_id>/...`.
8. `Type::slice()` broadened to cover SliceMut, not a new predicate.
9. Grammars + LSP deferred to R3 merge, not edited on their unmerged branches.
10. SliceMut loop re-slice `m = (move m).slice(..)`: support via inherit; if still E0902, document + move to R4.
11. (builder, step 1) Const initializer call: unknown callee -> E0100 first; resolvable callee -> E0901 (const fn).
    Const diagnostics now precede signature diagnostics (hoisted pass).
12. (builder, step 5) Alias bounds, all E0002: chain level > 64 (order independent: level = 1 + deepest alias the
    target names), resolved type name > 64 KiB (checked every `resolve_type` level), structural depth / resolve
    recursion > 512 levels (alias depth checked at each use site too), total alias expansion > 64 MiB of type text
    per program (superseded: P1 step 1b scales it to max(64 MiB, 16 B per source byte), see
    `fast-builds.md` Step 1b). Last one added after measuring: 2000 fns x 4 params of a 49 KiB alias took 18.7 s / 381 MB
    Debug; with the budget it stops in 0.25 s.
13. (builder, step 5) `Alias.variant` works for enum aliases (`enum_named` resolves aliases). Result alias
    `R.ok(..)` not supported (E0110); bare `ok(..)` with expected `R` works.
14. (builder, review fix) Constants: non-scalar const type or any struct / variant / `new` / array value in the
    initializer -> E0901 before checking it (hoisted pass runs before fields resolve). `[1, 2][0]` moves from
    E0102 to E0901.
