# Fixed arrays and borrowed slices (R1)

## Problem

Spec section 5 and 10 require `T[N]` fixed arrays, `[a, b, c]` initializers with expected element type, bounds-checked
indexing, and borrowed slices "through compiler-known view types and operations" whose representation includes
length. Nothing exists: parser rejects `[` in types and expressions with E0901. Runtime UTF-8 in Crux source (R2) needs
byte storage + byte views first.

## Approach

Types:

- `Type::Array` form: `element` + `length` (u64). `T[N]`, N = integer literal or previously declared integer constant
  (constant folding; N <= 2^31 prototype bound). Suffix binds tighter than `?`: `u8[4]?` = optional array. Repeated
  suffix `T[2][3]` = array of 3 `T[2]` (postfix applied left to right).
- Unsized `T[]` exists only internally as referent of a reference. Surface spelling `Slice<T>` (only spelling seen in
  addenda, `docs/archive/spec/Crux_Ownership_Refinements.md` view example) resolves to `&T[]` (SharedReference to unsized Array).
  Reusing the reference form means existing loan analysis (paths, last use, returned-borrow contracts, `from`,
  optionals/results carrying references) covers slices with no second mechanism.
- Copy/cleanup: array copyable iff element copyable. Prototype restriction: elements must be copyable and must not
  contain borrows/results/cleanup (E0901 otherwise). Owning arrays need per-element cleanup + partial init; deferred.

Expressions:

- Literal `[a, b, c]` requires expected `T[N]` with exactly N elements (E0101-class mismatch otherwise); each element
  checked against T. No inferred array literal without expected type (E0103 style "needs expected type").
- Index `x[i]`: x is array place, `&T[N]`/`&mut T[N]` (auto-deref one level like members), or `Slice<T>`. Index type:
  `usize` (lossless unsigned widening allowed by existing coerce). Constant index on fixed array checked at compile
  time; else runtime check -> panic category "index out of bounds" with source location (same panic path as overflow).
  Index of array place is a place: assignable when base mutable (`var` local, `&mut` deref). Through `Slice<T>`: read only.
- `.len()`: compiler-known method on arrays (constant `usize`) and slices (runtime length). No other hidden methods.
- Slice creation: explicit borrow `&a` / `&mut`-free shared borrow of fixed array has type `&T[N]`; where the expected
  type is `Slice<T>` the borrow expression is retyped to `&T[]` (unsizing). Only a direct `&place` converts
  (shipped: an existing `&T[N]` value does not; write `&*r`); loans are identical to the borrow. No other implicit
  conversions.
- No subslicing, mutable slices, or slice methods beyond `len` in R1 (spelling open; ROADMAP open questions).

Ownership: array place paths = whole array (indexing does not split loans; `a[i]` write conflicts with any live loan of
`a`). Writing `a[i]` while a `Slice` of `a` is live -> existing conflict diagnostic. Returning `Slice<T>` derived from a
local array -> existing local-escape rejection.

Lowering: `T[N]` -> `[N x T]`; `&T[N]` -> `ptr`; `&T[]` -> `{ ptr, i64 }`. Index -> bounds compare + `getelementptr`.

## File map

- `src/crux.hpp`: `Type::Array`, `length`; `Expr::ArrayLiteral`, `Expr::Index`, `Expr::Length`.
- `src/parser.cpp`: type suffix `[N]`, `Slice<T>`, literal and index expressions, assignment place.
- `src/checker.cpp`: resolve/equality/traits, literal/index/len/unsizing checks.
- `src/borrowing.cpp`: index as place projection of base (whole-array path), slice reads.
- `src/llvm_backend.cpp`: types, literal stores, GEP + bounds check, fat pointers.
- `src/formatter.cpp`: brackets layout if needed.
- `tests/test_compiler.py`: positive execution (O0/O2) + rejections.

## Verification

Execution: sum over array, mutate element, nested arrays, pass array by value (copy independence), pass slice, len,
index via `&mut T[N]`. Runtime OOB panics with location (exit nonzero, message). Rejections: literal count mismatch,
const OOB, non-usize index, write via slice, write through immutable binding, slice of local escaping via return,
mutation while slice live, `Slice<own T>` / owner elements (E0901). Full conformance Windows Debug + Release, Linux.

## Implementation notes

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
