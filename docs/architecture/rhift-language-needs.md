# Rhift language needs (RF2.e: L-6, L-3, L-7)

Rhift needs not gated at G1 (`C:/repos/rhift/docs/architecture/rhift-design.md` section 7). One section per need:
problem, approach, files, verify. Calls at the end (lane A D-numbers).

## L-6 Native flag sets

**Problem.** Every Rhift desc carries flag fields (`BufferUsage = .vertex | .copy_dst`). Spec section 14 has open
`c enum`s with `|` for C flags, but a native closed enum has no set type: callers OR raw integers.

**Approach (v1).** Library type plus one checker rule, no new syntax.
- `std::flags::Flags<E>` (`stdlib/std/flags.cx`): `{ pub bits: u32 }`, bit `i` = variant `i` of `E` in
  declaration order. Methods `empty`, `from_bits`, `raw`, `is_empty`, `contains`, `intersects`, `insert`,
  `remove`, `set`; `ops::BitOr` / `BitAnd` / `BitXor` / `Eq` conformances (c7 operators).
- Checker (`flags_element`, `flag_literal`, `operator_call` in `src/checker.cpp`): where a `Flags<E>` is expected,
  a variant literal `.v` or `E.v` of `E` becomes the initializer `{ bits: 1 << index }` (a constant). A binary
  operator whose left operand is such a literal and whose expected type is `Flags<E>` dispatches to the set's
  operator, so `.a | .b`, `E.a | .b`, `f.contains(.a)` and `takes(.a)` all read like C flags.
- `E` must be fieldless (E0102 names the payload variant) and have at most 32 variants (E0102).
- C ABI: one `u32` field, so the layout is `uint32_t`. A bind-c C flag enum stays a `c enum` (open, `|` built
  in); crossing over is `Flags<E>.from_bits(c.raw() as u32)` / `f.raw()`.

**Verify.** `test_native_flag_sets` (test_compiler.py): debug + release run of literals, operators, methods,
struct field, argument; E0102 for a payload enum and for a runtime `E` value where a set is expected.

**Gotcha.** `|` binds looser than `==` / `!=` (as in C): write `a != (b | c)` or bind the set first.

## L-3 Test skip with reason

**Problem.** GPU tests must not pass on a machine without an adapter (C3 gate rule: skip != pass); the runner had
pass / fail / expected panic only (D637-D640).

**Approach.** `std::test::skip(reason): never` (`stdlib/std/test.cx`) prints `crux-test-skip <reason>` and exits 77.
The runner (`run_unit_tests`, `src/project_main.cpp`) treats a test whose process printed that line and exited 77
as `skipped`: message = reason, human line `test m::x ... skipped: reason`, summary `N passed; F failed; S skipped;
X filtered out`, JSON `"status": "skipped"` + `test_summary.skipped`. The binary restarts at the next test, as after
a panic. A skip never fails the run; an expected-panic test that skips is skipped.

**Verify.** `test_unit_test_skip` (test_project.py): two skips + one pass, reasons, counts, exit 0, marker hidden.

## Calls

- D1045 (L-6): `Flags<E>` is a std library struct plus one checker coercion (variant literal -> one-bit set where
  a set is expected), not a `flags enum` declaration form (spec 14: no flag-specific second enum syntax).
- D1046 (L-6): v1 coerces variant literals only (`.v`, `E.v`); a runtime `E` value needs `Flags<E>.from_bits(..)`
  until an enum-index query (spec section 13 variant queries) lands; E0102 otherwise.
- D1047 (L-6): storage is `u32` (VkFlags, D3D12 flag enums are 32-bit); more than 32 variants is E0102. A
  64-bit set (`VkFlags64`) is a later `Flags64<E>`.
- D1048 (L-6): `bits` is public so C values map in and out and unknown bits survive a round trip (as an open
  `c enum`); the set has no invariant to protect.
- D1049 (L-3): skip = print a marker line + exit 77 (no unwinding exists, spec section 8), not a runtime hook in
  the test harness; the runner needs both the marker and status 77, so a test printing the marker text and then
  panicking still fails.
- D1050 (L-3): skipped is its own status and count; skips never fail `crux test` (CI reads `test_summary.skipped`;
  a `--fail-on-skip` flag can come later).
- D1051 (L-3): `skip` outside `crux test` exits 77 (the automake skip status) after printing the same line.
