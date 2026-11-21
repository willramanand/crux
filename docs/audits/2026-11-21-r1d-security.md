# R1d 128-bit integers security review 2026-11-21 (step 6, base 8893ff1)

Scope (int128.md `### 6`): the four places R1d added trusted-base code or host arithmetic on untrusted input:
(a) integer literals + constant folding in the checker (`Wide = _BitInt(256)`, `src/checker.cpp` fold, lexer
literal scan), (b) the vendored compiler-rt builtins (`third_party/compiler-rt`, built into `int128.a`, embedded in
`cruxc` and linked into every program that divides / casts 128-bit values), (c) the link of those helpers (driver
`src/main.cpp` link list), (d) the lowering guards that keep zero divisors and `min / -1` away from the helpers.
Trust model: Crux source is untrusted (a package from anywhere); the vendored sources, the toolchain and the
build are trusted once pinned. Threats: host UB / crash / unbounded time in the compiler, a supply-chain swap of the
helpers, a different helper than ours linked (libgcc / CRT version skew), a helper reached with inputs it traps or
is UB on (x86 `idiv` #DE on zero / overflow inside `__divti3`).

FAST MODE phase end: no RED runs (each row names its test; the tests ran green on the tip, Win + Linux).

| # | Input | Threat | Bound / check | Test | Verdict |
|---|---|---|---|---|---|
| a1 | integer literal text (decimal, hex, any length) | quadratic / unbounded time, host overflow | literal value accumulates in fixed 256-bit `Wide`, out of range -> E0501 (no growth with digit count) | `test_int128_security` (a): 100k + 1M digits, decimal + hex, each E0501; 1M < 5 s, 1M / 100k time ratio < 30 (quadratic = ~100). Measured Win Debug: 100k 18 / 12 ms, 1M 27 / 26 ms (dec / hex; process start dominates) | ok |
| a2 | constant folding (`+ - * / % << >>`, casts, wrapping ops) on 256-bit host values | signed overflow / shift UB in the compiler | bounded ops on `_BitInt(256)`, range check before narrowing, E0501 on trap | ASan + UBSan (`build-linux.sh --sanitize`, `UBSAN_OPTIONS=halt_on_error=1`, WSL ext4 mirror): `test_compiler.py -k test_int128 -k test_wrapping -k test_negative_cases -k test_constant_array_lengths -k test_large_constant_array_literal` 9 tests OK (incl. the 6.5k-check boundary matrix), 0 `runtime error` lines | ok (closes debt R1d.1 UBSan line) |
| a3 | fuzz corpora (lexer, parser, checker, borrow, formatter, manifest, symbolize, lsp) | crash on literal / fold inputs | replay under the same ASan + UBSan build | `ctest -R "fuzz-replay\|type-parser"` 10/10, 0 `runtime error`; no new seeds for `+%` forms (debt R1d.4) | ok; long fuzz run -> HX |
| b1 | vendored compiler-rt sources (25 files + LICENSE) | supply-chain swap, silent edit | MANIFEST sha256 per file + `source 6dfe1677` pin; `vendor_llvm_headers.py --check` | ctest `compiler-rt-vendor` (fast tier, G2 Win + Linux) | ok |
| b2 | helper archive build | network / host-dependent inputs | in-tree sources only, fixed flags (`-O2 -ffreestanding -fno-builtin`), no libc calls (archive undefined = own members + Windows `_fltused`) | `runtime-embed` (archive symbol table has every helper) | ok; self-containment test still debt (R1d.2) |
| b3 | license | redistribution terms not shipped | compiler-rt `LICENSE.TXT` (LLVM Apache-2.0 WITH LLVM-exception + legacy UIUC / MIT) differs from `third_party/llvm/LICENSE.TXT`; was not installed -> now `share/licenses/crux/LICENSE-compiler-rt.txt` | `cmake --install build --prefix <scratch>` lists the file (manual, 2026-11-21); no automated install-tree test (debt) | fixed (fd9c51c) |
| c1 | link order | libgcc / CRT helper wins (version skew, different semantics) | link list = module objects, `panic.o`, `int128.a`, then toolchain libs; first definition resolves | `test_int128_security` (c), Linux: `__divti3`, `__umodti3`, `__floattidf` each defined once in the exe (`nm -S`), size == the `int128.a` member's. Windows: neither the MSVC CRT nor the UCRT defines these (step 2 measurement), so `int128.a` is the only source | ok (closes debt R1d.2 "defines each helper once") |
| d1 | `/` `%` on i128 / u128 | helper reached with zero divisor or `min / -1` (UB / #DE) | lowering emits `icmp eq b, 0` -> P0002, then for signed `a == min && b == -1` -> P0001, before the one `sdiv` / `srem` / `udiv` / `urem` LLVM lowers to the helper | `test_int128_security` (d): IR regex per fn (sd, sm, ud, um) at O0: guard -> panic block -> continue block -> div; exactly one div per fn; runtime traps P0002 / P0001 in `test_int128_helpers_link_and_run` O0 + O2 | ok |

## Notes
- G9 (paired A/B vs 0.3.20, `benchmark_builds.py` 10k + lowering_mix): deferred to HX. Windows CPU 13-41 % busy
  from the other lanes (5 samples); noisy numbers not recorded (memory `shared-bench-host`). By construction a
  no-i128 program differs only at shift sites (D48 count-width guard) and links one more lazy archive (D531).
- Residual: traced builds on Windows put the 8-byte resource header before the payload, so a traced `i128` heap
  value may be 8-aligned (IMPLEMENTATION.md Runtime; debt line). Untraced builds use host `malloc` (16).
- Gates on the tip: see ROADMAP R1d sign-off.
