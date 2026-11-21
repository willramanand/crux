# Fixed arrays and borrowed slices (R1)

Condensed at D4 (docs-consolidation.md): R1 done. Full original text (approach, file map, verification):
`docs/archive/design/arrays-slices.md`. Follow-up phase: `r1c-array-view.md`.

## Problem

Spec section 5 and 10 require `T[N]` fixed arrays, `[a, b, c]` initializers with expected element type, bounds-checked
indexing, and borrowed slices "through compiler-known view types and operations" whose representation includes
length. Nothing exists: parser rejects `[` in types and expressions with E0901. Runtime UTF-8 in Crux source (R2) needs
byte storage + byte views first.

## Decisions (from the implementation notes)

- Slice = `SharedReference` to `Type::Array` with `length == Type::unsized`; display name `Slice<T>`. Unsized
  places are legal only as base of index / `.len()` / borrow (`allow_unsized` flag in checker).
- Lengths: integer literals only (dec/hex/bin, `_`), <= 2^31. Path lengths (`u8[N]`) = E0901 until constant
  folding of declared constants exists.
- Element trait checks (copyable / cleanup / results) need settled nominal traits: struct fields and signatures
  resolve before the trait fixpoint, so `validate_array_storage` re-runs after it (`Program::traits_final`);
  bodies check immediately. Regression: forward-declared `struct A { o: own i32; }` as `A[2]` field -> E0901.
- Lowering keeps aggregates as LLVM SSA values (existing struct design). Measured on clang 23.1.1, Windows:
  - 4096-element literal as insertvalue chain: 20 s at -O0 -> constant literals now emit one constant aggregate
    (0.4 s). Non-constant elements still use insertvalue (fine for small arrays).
  - by-value copies of struct/array (copy test): 4 KiB 1.7 s, 8 KiB 5 s, 16 KiB 18 s, 32 KiB 83 s; 64 KiB
    crashes clang (-O0 isel segfault, -O2 OOM).
  - -> prototype bound: any value containing arrays <= 4096 bytes (E0002). Lift via memory lowering (ROADMAP R1b).
- Non-Windows functions carry `"probe-stack"="inline-asm"` so large frames touch guard pages (Windows: __chkstk).
- Runtime OOB = `P0006` with source location; constant OOB on fixed arrays = E0501.
- Formatter: `[` after type/operand = Tight (no space), literal `[` = List (wraps like call arguments).
- Milestone review fixes: index expressions run under a shared reservation of the base paths (an index that
  replaced the base's owner was a use-after-free); each `[N]` suffix counts toward the 256 nesting limit (deep
  suffixes overflowed the checker stack); every resolved type, including optional/result wrappers in bodies, is
  checked against the 4096-byte bound; `_4` is a constant name, not a literal; `SliceMut` reserved (E0901).
  References/slices to arrays > 4096 bytes stay rejected (a deref copy could otherwise bypass the bound) until R1b.
- R1b (`aggregate-memory.md`) superseded the SSA lowering and the 4096-byte bound: aggregates live in memory, and
  every value type (references/slices to arrays included) is bounded at 1 MiB of exact layout.
- R1c (`r1c-array-view.md`) added `SliceMut<T>`, `x.slice(start, end)`, repeat literals, constant lengths and type
  aliases.
- Not done: iteration sugar, arrays of owners/results, grammar support in editors (R3).
