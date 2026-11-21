# Project audit 2026-11-16 (read-only, head 5a06e2a)

No soundness hole found: ~70 soundness probes, ~30 runtime-check probes, 3,200 random source mutations. No
use-after-move, dangling borrow, double free, leak, unchecked UB, or Debug vs `--release` difference.
Coverage gap: `borrowing.cpp` 730-1925 probed, not read line by line. Not audited: `target*.cpp`,
`source_plan.cpp`, `process_capture.cpp`.

| # | Sev | Finding | Fix | Slot |
|---|---|---|---|---|
| 1 | blocker | `T[1][1]…` suffixes unbounded: 1,500 -> checker stack overflow; type name rebuilt per level (O(n^2)) | count suffixes vs nesting limit -> E0002; lazy display names; tests 257 + 10,000 | R1 fix-up |
| 2 | should | cache race: concurrent builds same source can record wrong binary; `write_file` checks before close; trace/non-trace share dir | per-run temp dir + OS lock + atomic rename, key last; check stream after close | Quality |
| 3 | should | only first error reported (`Source::fail` throws) | diagnostic collector, error type, per-decl/fn recovery, parser resync, cap | R3 step 0 |
| 4 | should | borrow/liveness loop fixpoint exponential in nesting (depth 15 -> budget E0002 on valid code) | CFG + worklist dataflow | R4 |
| 5 | should | suite 886 serial cold builds (~195 s): self-hash 46 ms, runtime C recompiled each build 52 ms; pre-push no tests; no sanitizers/fuzz | embed compiler id, shared runtime object cache, parallel tests, ASan+UBSan config, libFuzzer harness, ctest subset in pre-push | Quality (before R1b A/B) |
| 6 | should | IR built as untyped strings; invalid IR reported as toolchain error E9001 | typed IR-builder layer; IR rejection = ICE with IR dump | R1b |
| 7 | should | may-conflict loan reported E0902 "unsupported"; E0202 message always "merged/conditional" | E0202 for any may-conflict; E0902 only imprecise alias identity; separate messages | R4 |
| 8 | low sec | files read whole before size check; no regular-file check | stat first, read <= limit + 1 | Quality |
| 9 | nit | panic text generic; absolute source path in binaries | per-code message, one global per category; module-relative paths | R1c |
| 10 | should | `pub fn leak(): Private` accepted | reject (spec clarified) | R4 |
| 11 | nit | CRLF file -> mixed endings after fmt | treat `\r\n` as line end; `newline` setting | R3 |
| 12 | nit | 257-term flat sum rejected (chain counted as depth) | iterative left-assoc chains | R4 |
| 13 | nit | lock entries loaded before validated | **fixed R6a** (D-C1, `r6a-tooling.md`): `locked_selection` checks every entry (id `p_`+hex, declaration digest 2..32 hex, path relative / no NUL / absolute only on another root name, duplicates) and reaches it from the root over the lock edges before any `package_at`; then loads root-outward, opening a target only at the path its declaring manifest names (else stale). PKG0007 named messages. Test `test_project.py` `test_lock_entries_validated_before_loading` (7 malformed locks, each fails on old code) | R6 |
| 14 | nit | arrays-slices.md says `&T[N]` value converts to Slice (impl rejects, matches amendment) | fix doc | R1 fix-up |
| 15 | nit | fingerprint = two unpadded FNV-64 hex (ambiguous) | fixed width or BLAKE3 | Quality |

Spec questions answered by user 2026-11-16 -> `docs/archive/spec/Crux_Arrays_Text_Amendment.md` "Clarifications": float casts truncate
then check; private types in `pub` interfaces rejected; `while (true)` without `break` diverges.

Checked fine: checks identical O0/O2; `a[f()] += 1` place evaluated once; const folding edges; recursive by-value
layouts rejected; slice escape via optional/result/scope rejected; owned temps cleaned on `try` exit; cross-module
privacy; formatter idempotent, BOM, safe refusal.
