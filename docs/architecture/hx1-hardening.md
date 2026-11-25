# HX1 hardening pass

Status: plan, 2026-11-24. Source: `ROADMAP.md:1432-1437`, `docs/hardening-debt.md` (1719 lines, 1102 open `- [ ]`).
Place in order: after R6a, before H9 Win/Linux -> HX2 (light) -> G1 Rhift triangle (`ROADMAP.md:17-19`).

## 1. Problem
- Fast mode left 1102 open debt lines. Full gates never ran on tip since R4c c8 (L102), R5.7 (L384-L385), H1.7 (L718-L721): no G3 / G4 / G10 / Release / libFuzzer / T1-T3.
- Known holes still open:
  - L1597: ref struct with drop fn → two `&mut x` live, compiler accepts it, program runs.
  - L1609: split views escape the unsafe block, unchecked.
  - L22: E0860 skips generic bodies. `thread::start` landed → Atomic<T> Share / Transfer markers rest on a check that has gaps.
  - L1372: linear admission checked only at inference.
  - L1453: F raw writes unchecked.
  - L1392: std-unit E9000 dropped → exit 1, status success, no diagnostic.
  - L1391 / L418: closure instances ICE under RECHECK.
  - L581 / L1587: `a..=MAX` → endless loop at release.
  - L1644: `copy` launders loans.
- Stale lines: fixed in code, box still open.
  - L23: `.slice` gone from std/ffi.cx.
  - L1618: AllocRef, fixed fc26ee54 (D860).
  - L893: L30 test at `tests/test_compiler.py:22715`.
  - L154: guarded at `src/borrowing.cpp:6615`.
  - Dead targets: `sp7`, `R4a+ sp6*`, bare `HX`, `fast mode`, `n/a`.
- G1 = Vulkan / D3D12 through bind-c, c structs, bitfields, callbacks, Win + Linux → C interop + borrow + std must be sound on both hosts before H9 / HX2.

## 2. Approach
- Each open line gets one of 3 outcomes:
  - **fix**: test included; RED if it is a guard.
  - **tick**: stale or covered by a gate run; cite the evidence.
  - **move**: append `-> <Phase>` to the last field.
- Allowed destinations (open ROADMAP rows):
  - HX2: soundness / net / save / untrusted-input only.
  - HX3 (after G2): polish, nits, LSP / editor / doc / debugger variants.
  - P2: perf (memory fast-builds-goal: no perf work before Rhift).
  - R6b: std OS breadth.
  - H9 / H9.x: macOS, arm64, variadics.
  - H4.2c, H4.4, R8.8 (R8-owned files), GE.3 (ref struct ergonomics), R5d / R5e, PK, N, `user call`.
  - Feature-blocked lines keep their feature row id.
- Priority within a step: soundness -> G1 path (C interop, layout, Linux legs) -> matrices -> triage the rest.
- RED rule: every new or unproven soundness guard must fail on the old binary.
  - Old binary = merge-base worktree in `C:\repos\tmp\hx1-<n>\`.
  - Evidence line goes in Implementation notes.
  - Pins that cannot fail on old code (L67, L687, L788): say so, tick.
- Matrix rule: each fast-mode feature gets {O0, O2} x {Win, Linux G4} x the shapes its lines name. Borrow features also get model / differential cases.
- Shared files:
  - `docs/hardening-debt.md`: each step edits only its own lines (distinct hunks).
  - `tests/test_compiler.py` (25080 lines): add next to the area's existing tests, never at EOF.

## 3. File map / lanes
| Lane | Steps | Owns (no other lane edits) |
|---|---|---|
| A | HX1.2 -> HX1.3 | src/borrowing.cpp, src/borrow_cfg.cpp, src/borrow_*.hpp, tests/borrow_model/, tests/borrow_shapes.py, tests/borrow_diff.py, tests/test_borrow_harness.py, tests/fuzz/fuzz_frontend.cpp |
| B | HX1.4 -> HX1.5 | src/checker.cpp, src/parser.cpp, src/codegen/instances.cpp, src/lowering/, src/layout.cpp, src/bind_c/, tests/interop_twins/, tests/fixtures/gpu_layout/ |
| C | HX1.6 -> HX1.7 | stdlib/ (except thread.cx / sync.cx / atomic.cx = R8, lane B), runtime/, src/lsp/, src/doc/, src/project*.cpp, src/build_cache.cpp, src/noop.cpp, src/main.cpp, tools/fmt-cx/, editors/, scripts/, tests/test_{lsp,sanitizers,tsan,debugger,project,fmt_cx,manual}.py, tests/fuzz/ (except fuzz_frontend.cpp) |
| all | HX1.1, HX1.8 | docs/hardening-debt.md, scripts/debt_check.py, this doc, ROADMAP.md, STATE.md |

- Order: HX1.1 alone first → A, B, C in parallel (disjoint files; serial within a lane, B is serial because both its steps edit checker.cpp) → HX1.8 alone on the merged tip.

## 4. Steps

**HX1.1 [S] Gates on tip + debt tooling (M)**
- Scope:
  - Gate lines: L8, L26, L27, L102, L384, L385, L718-L721.
  - Every "Linux / G4 / G10 not run" line whose test is already a ctest.
  - Cross-cutting tags all / tests / test / perf / bench / flake / process / H1 (~110 lines): tick, or re-tag to the owning area.
- Write scripts/debt_check.py:
  - Area = first field minus a leading `(..)`.
  - Resolved = `[x]`, or last field ends `-> <allowed>`.
  - Flags: `--area a,b`; exit 1 if anything unresolved; `--self-test`.
- Run `scripts/phase_end.ps1 -Only A1,A2,A3,B0,B1,B,B2` on main tip.
  - Each failure → new debt line tagged with its area; the owning step fixes it.
  - Flakes L196, L202, L239, L1308: rerun 3x, then keep or tick.
- Check: `debt_check.py --self-test`; logs in `C:\repos\tmp\hx1-1\` summarized in notes; `debt_check.py --area all,tests,test,perf,bench,process,H1` exit 0 (`flake` dropped: no line carries it any more, and an area with no lines now exits 2).

**HX1.2 [O] Borrow soundness + RED (lane A, L)**
- Scope: L146-L210 (sp* engine rows), L319-L320, L1564, L1586, L1597, L1609, L1640, L1642-L1643, plus borrow-tagged rows in L607-L848 that are not model or oracle-run rows (those go to HX1.3). L685 pulled in from HX2 (same files).
- Fixes:
  - L1597: dropping a ref struct with a drop fn = exclusive use of its carried loans. Seam ~`src/borrowing.cpp:5433` from_field (debt cites :5053, drifted).
  - L1609: sibling-group loan over `from_raw_parts_split` views (`src/borrowing.cpp:5604`).
  - L157, L160, L179, L182: re-check now that ref fields + generics have landed → test or fix.
  - L154: tick (stale).
- RED: L609 (forced missed def → E9000), L685 (oracle_verify seeded mismatch), L203, L1479 (dropping `shipped_std` fails A9), and the new L1597 / L1609 guards.
- Move:
  - Meter / perf rows (L163, L169, L181, L184, L186, L192, L193, L205, L636, L696, L700, L793, L834, L847, L848) → P2.
  - Rows whose target is a dead `sp7` / `sp6*` → fix, or move to a live destination.
- Check: targeted `-k borrow`; G3 with `CRUX_INTERNAL_SPARSE_CROSSCHECK=1` → 0 E9000; `borrow-diff` fast.

**HX1.3 [O] Borrow test matrices + oracle tiers (lane A, L)**
- Scope:
  - L147-L149 (StringView D776), L155, L162, L164-L168, L170, L264, L270, L273, L275.
  - L607, L608, L634, L635, L794, L796, L818, L837.
  - Closure model rows L1412, L1413, L1420, L1426, L1429, L1449; L1562, L1571, L1611, L1636-L1638, L419.
  - L266, L267, L276-L278, L1384 → GE.3.
- Do:
  - Model generators + seeds:
    - ref struct fields + `&R` two-level loans
    - store_through on Slice / SliceMut / nested fields
    - move_restore shapes
    - closure captures (`&mut` reborrow, by-copy `&T`, nested, `&Fn`, `own FnOnce`)
    - split items and StringView loans
  - Add `borrow_shapes.py` cases.
  - Run: slow tier `--oracle`; crosscheck on full ctest + slow corpora; libFuzzer borrowdiff on Linux at the D96 run count.
  - Bugs found → fix in the same step.
- Check: `borrow-diff-slow`; model slow tier 20k seeds with unsound 0; libFuzzer 0 crashes; `debt_check.py --area borrow` exit 0.

**HX1.4 [O] Checker / generics / closures soundness + matrices (lane B, L)**
- Scope (~250 lines), tags: generics, closures (non-model rows), checker, lang, interfaces, operators, dyn, params, parser, diag, match, text, char, utf8, strview, markers, modules, cache, atomics (L25), lang-sealed, errors, statics (L13-L16).
- Fixes:
  - L22: check E0860 at definition, or bound the Atomic markers on T.
  - L1372: linear admission in signatures / annotations (`src/checker.cpp:2153`).
  - L1453: raw writes of F (`src/checker.cpp:15620`).
  - L1392: E9000 plumbing (`src/codegen/instances.cpp:1070`, `:1138`).
  - L1391 / L418: recheck ICE.
  - L878: guard the clone field list at compile time. L880: recheck on cache hits.
  - L581 / L1587: range overflow at the type max.
  - L300: index_mut arity mismatch silently skipped (`src/checker.cpp:10208`).
  - L398 (1): `&mut` to a params slot silently becomes shared.
  - L1442, L1444: open BUG lines.
- RED: L1068, L1358, L1473, L801, plus every new guard above.
- Matrices: params (R5.8), `$"` handlers (L334-L336), range-for (L586-L592), if-let / guards (L567-L575), fn pointers (L256-L260), statics (L13, L16).
- Move: diagnostic wording / polish → HX3.
- Check: G3 + `generic-recheck` (`CRUX_INTERNAL_RECHECK_INSTANCES=1`) 0 E9000; G4; `debt_check.py` on these tags exit 0.

**HX1.5 [O] C interop / ABI / layout / unsafe for G1 (lane B after HX1.4, L)**
- Scope (~150 lines), tags: abi, bind-c, layout, unsafe, raw-memory, c-strings, interop, view, lowering. L17 stays H4.3b.
- Fixes:
  - L292: refuse native bool by resolved type, not spelled name (`src/checker.cpp:2567-2573`; debt cites :2059).
  - L528-L529: c enum range checked at the declaration; refuse deref through an opaque alias.
  - L521: replace the `logic_error` throw with an assert + test.
  - L524, L533: caches keyed by `Expr*` / `Phases`.
  - L1644: refuse `copy` / `copy_nonoverlapping` of a borrow-carrying T, like `read` (D665).
  - L1319: user `repr` / `from_repr` silently shadowed by the built-ins. L1504.
- Linux legs in G4: L508, L519 (add pointer fields, f32 + bitfield, 2-D arrays, i128 union), L520, L522, L526, L531, L540, L226, L232, L971, L975, L977, L982.
- G1 risk:
  - L227: measure bitfield codegen against clang (Vulkan instance arrays) → G1 risk list.
  - L525 + L412: nullable pointer / fn-pointer fields in c structs → H4.2c (call 1).
- RED: L1266 (E0801-E0803).
- Matrices: bitfields (L229, L233), GPU layout (L249), c enum / opaque, c strings (L576), unsafe checks (L976-L978), Uninit (L974).
- Move: macOS / arm64 rows (L348, L509, L513, L518) → H9. L1119 / L1120 stay HX2.
- Check: `c-*-twins` on Win + G4; G5 with `CRUX_INTERNAL_SINK_CHECK=1`; G6; `debt_check.py` exit 0.

**HX1.6 [O] Std + runtime soundness + matrices (lane C, M)**
- Scope (~120 lines), tags: std, std-map, std-set, std-hash, std-string, runtime, interior, io, std-io, threads, plus fs security rows L351, L369, L374 and io / fs test rows L337-L375. R8-owned rows: validate the destination only.
- Fixes:
  - L307 / L1408: shrink_to_fit failure → keep the block; test with a shrink-failing allocator.
  - L327: Arena (Share check vs D860, align > 16 carve). L288: stale vs D860 → tick.
  - L1381: hard-coded `DROP_SLOT` → static_assert or intrinsic.
  - L1366 / L1367: aligned-alloc slack; debug size / align check on free.
  - L345: cap on the env retry loop.
  - L370: verbatim `push` of `..` → normalize or refuse.
  - L352: align-4 stack buffers.
  - L343: `crux test` binaries never set POSIX args.
- RED: L1292 (Cell O2 miscompile on old code).
- Matrices:
  - io / fs / path Linux legs: L338, L342, L347, L359-L361, L366, L368, L371.
  - L1610 split_*_mut: noncopyable, drop, ZST, O2 UB checks.
  - L1653: map model diff + Failing sweep.
- Move: OS breadth → R6b; perf (L333, L363, L372) → P2; fs ACL / temp-name hardening → HX2.
- Check: targeted std tests; `sanitize-address` (Win) + G4 ASan / LSan; G4; `debt_check.py`.

**HX1.7 [O] Tooling + untrusted input (lane C after HX1.6, L)**
- Scope (~300 lines), tags: lsp, editors, editor, vscode, doc, docs, manual, debug, fmt, fmt-cx, sanitize, symbolize, int128, vendor, project, build, build-config, tooling, tools, ergonomics, crux, link, security (L1346, L1348, L1501, L1603, L1604), plus L12 and L19.
- Fixes:
  - L504: libFuzzer target for crux.toml / crux.lock / formatter config / source plan.
  - L505: Linux ENAMETOOLONG lock-path test.
  - L312: `libs` substring match on `address` → cache miss. L313: empty `libraries` list still writes an entry.
  - L1346 / L1348: `@embed` TOCTOU + hard links. L1604: bind-c TOCTOU.
  - L124: Windows libFuzzer.
  - Long fuzz runs: L123 (`fuzz_lsp` 1 h, Linux ASan + Windows), L721 (`fuzz_symbolize` 1 h).
  - L432: fuzz nested H5 conditions + RED for E0120-E0122 / E0804.
- RED: L54, L59, L1403 (cache keys), L1151, L744, L559.
- Move: polish → HX3 (call 3); vendor aarch64 → H9. H5.3a slice 2 rows keep their ids.
- In-step security review: bound sizes + counts at each trust boundary, one test per mitigation.
- Check: new fuzz targets 0 crashes at the D96 run count; lsp ctests; G4; G11; `debt_check.py`.

**HX1.8 [O] Phase end + ledger + exit (all lanes merged, M)**
- Gates:
  - Full `phase_end.ps1` (A1-B2 + T1-T3). Quiet host: check Windows CPU, not WSL loadavg (shared-host memory).
  - `phase_bench.py` record; G5 with SINK_CHECK; G6; G11.
  - Re-record perf-gate pins: L150, L593, L846.
- Concept ledger (D-C222):
  - Features since the SR doc (a780a913, 2026-11-22): L, R5, R6a, R8, H4, H5, SA cuts.
  - Per feature: concepts added / retired → new "HX1" column in `docs/architecture/simplicity-review.md:233-250`.
  - Net vs the ~145 target (`docs/architecture/simplicity-audit.md:33` and `:41`). Over budget without a retirement → user call; does not block exit.
- Security pass over HX1 diffs that touch persistence or untrusted input (HX1.6, HX1.7). Review HX2 entries: soundness / net / save / untrusted only.
- `debt_check.py` (all areas) exit 0.
- ROADMAP:
  - Tick HX1.
  - Fix the stale "HX1 before S1 fmt" (`ROADMAP.md:96`, `:1433`).
  - Mark H4.2c as a G1 gate.
- STATE next = H9 Win/Linux.
- Check: phase_end verdict PASS; reviewer high.

## 5. Verification plan
- Per commit: builds alone + G1 G8 G2 G7.
- Step end: G3 full Debug on tip, plus the lane gate:
  - Lane A: CROSSCHECK + `borrow-diff-slow`.
  - Lane B: `generic-recheck`, G4 twins, G5.
  - Lane C: G4, ASan, fuzz.
- Every fix ships a regression test; every soundness guard is shown RED on the old binary.
- Reviewer effort: high for HX1.2-HX1.7 (soundness / save / security / threading); medium for HX1.1. Verifier only when review fixes land in net / save / security code.
- Scratch: only `C:\repos\tmp\hx1-<n>\`, deleted at step end except logs the lead keeps.

## 6. Format bump, security review
- No format change planned. If HX1.7 changes lock / plan schema:
  - Lock: bump `format_version` (`src/project.cpp:618` write; `:1329`, `:1430`, `:1649` read).
  - Plan: bump `schema_version` (`src/project.cpp:1462`).
  - No migration (memory autonomy-refactors).
- bind-c manifest changes: bump `manifest_schema_version` (`src/bind_c/manifest.hpp:16`).
- Compiler cache keys carry `CRUX_BUILD_ID` (`src/main.cpp:835`) → no manual bump.
- Security review points: HX1.7 (in-step) and HX1.8 (pass).

## 7. Calls (default taken; user may overrule)
1. L525 + L412 (Vulkan `pNext`, NULL callback fields) → H4.2c (`ROADMAP.md:877`), marked as a G1 gate, lane B right after HX1.5. Reason: bind-c maps pointer fields as non-null (`src/bind_c/bind_c.cpp:606`).
2. Perf rows → P2; HX1 only measures and records.
3. LSP / editor / doc polish → HX3. Overrule option: an R3 E2 row (per the R3 best-editor memory).
4. Ref struct ergonomics rows → GE.3.
5. L685 pulled from HX2 into HX1.2; the other borrow HX2 rows stay in HX2.
6. L1609: sibling-group loan rather than a doc-only unsafe obligation.
7. R8-owned threading lines left alone while R8 is in flight; destinations validated only.
8. D-C329 (HX1.6, L1414): `DROP_SLOT` stays a hand constant; a slot shift is caught at run time by the size-8 check
   in `AllocRef.shared` (assert names the cause). Compile-time `drop_slot` intrinsic -> HX2. Overrule: intrinsic now.
9. D-C330 (HX1.6, L354): a `--test` runner hands its whole argv to std::env (runner flags included), as Rust's
   harness does. Overrule: strip the `--crux-test-*` flags.
10. D1000 (HX1.2, L1613): a use of a value carrying loans that may reach through them (its destructor at scope end,
    `&t`, `&mut t`, a `&mut self` method) accesses each carried loan's place one level below, at a reserved split
    origin (`carried_use_origin`). It conflicts with a live reborrow through a field (`&mut *t.r`), not with K16c split
    items. Rejected rather than documented as sound: the old binary ran a destructor write through `t.r` while `p`
    was live. The value's own loans are permitted as a union, so `from self, buf` results still check.
11. D1001 (HX1.2, L1625): each `from_raw_parts_split` view takes a loan below every anchor loan at its call site's
    split origin (call 6 built). Sibling views never conflict; anchor use conflicts for the views' whole life.
12. D1002 (HX1.2, L701): `CRUX_INTERNAL_BORROW_SPARSE_FAULT=oracle` = seeded oracle_verify mismatch (test-only hook,
    CROSSCHECK only). Meter / perf rows of the borrow engine -> P2 (call 2); slow-tier / model / corpus-run rows ->
    HX1.3; precision-only rows (sound refusals) -> HX2.
13. D-C331 (HX1.7, L1346 / L1348): `@build::embed` refuses any file with a link count > 1 (E0890), even a second
    name inside the package; the opened handle's final path must sit under the package root (unreadable = refused).
    bind-c gets `--confine <root>` from `crux build`. Race seams `CRUX_INTERNAL_EMBED_RACE` /
    `CRUX_INTERNAL_C_IMPORT_RACE` are test-only. Overrule: accept in-package hard links (needs an inode walk).
14. D1003 (HX1.3): libFuzzer borrowdiff ran time-capped (4 h, 8 jobs) instead of the D96 run count: the ASan build
    does ~4-5 exec/s per job, so 28.2M runs = days. The full-count campaign (or a non-ASan borrowdiff build) -> HX2
    debt row. Overrule: run the full count on a dedicated host.
15. D911 (HX1.4, L1499): a raw-memory write of an Fn-bounded `F` value (`p.write(f)`) stays unchecked, like any
    write of a borrow-holding value through a raw pointer: unsafe code's obligation. Reads of F out of raw memory are
    E0102 (D665) and F never flows into an unbounded `T` (E0204), both pinned. Overrule: E0102 on the write too.
16. D912 (HX1.4, L878): `Instantiator::clone` field lists are guarded by `static_assert` size pins on `Expr` /
    `Stmt` / `Function`, active on the MSVC x64 Debug build only (gate host; other layouts skip). A new field fails
    the build there until it is copied (or knowingly skipped) and the size bumped. Overrule: a reflection-style field
    table or a clone unit test per field.
17. D913 (HX1.4, L280): fn pointer `==` / `!=` stays E0102 (no equality); spec 11 lists fn pointers as copyable only.
    Overrule: address equality (C semantics; same fn may differ across CGUs / instances).
18. D914 (HX1.4, L1672): `AllocRef` Share + Transfer over a Cell-counting / non-atomic shared allocator is a soundness
    hole in std, not a checker rule; fix belongs to R8 before spawn consumes Transfer. Default: split AllocRef
    (heap-only Share + Transfer vs shared = neither). Overrule: allocator param on ArrayList, or drop the opt-ins.
19. D915 (HX1.5, L1940): `memory::copy` / `copy_nonoverlapping` of a borrow-holding `T` stays accepted. A copy is a
    store into a place whose type already carries its loans, like `p.write(v)` (accepted for a borrow), and never
    yields a lifetime-free value in checked code (the D665 reason for refusing `p.read()`). SA.12 `put<ref T>`
    (`test_store_into_mut_param`) and std `replace` rely on it. Overrule: refuse outside `<ref T>` store generics.
20. D916 (HX1.5, L1505): a user method named like a built-in conversion (`D.from_repr` on a distinct, `K.from_raw`
    on a c enum) is E0101: the built-in always wins, so the method could never be called (`repr` already collides
    with the field). Overrule: let a user method replace the built-in.
21. D917 (HX1.5, L266): bitfield codegen gap vs clang = P2, not a G1 blocker. Win O2, VkAsi fill + sum 1024 x 100k:
    Crux 0.187 s vs clang 0.139 s (1.34x); plain-field control 1.15x -> ~1.17x bitfield-specific (covering-byte
    `i24` stores D813 + P0004 store checks). Overrule: aligned storage-unit load / store now.
22. D918 (HX1.5, L288): a `@layout::packed` record under `@layout::gpu` is accepted when every member offset equals
    the oracle (no padding to drop); record size / align vs the GPU rule stays unchecked (L286 -> HX2). Overrule:
    refuse packed + gpu.

## 8. Exit
- `debt_check.py` exit 0 for all areas: every line is `[x]` with evidence or moved to an allowed phase.
- L22, L581, L1372, L1391, L1392, L1453, L1597, L1609, L1644 fixed, each with RED evidence.
- phase_end PASS on the merged tip, both hosts; ledger column added to SR §4.
- ROADMAP HX1 ticked; STATE updated.

## Implementation notes
(per step: RED evidence, gate log paths, moved / ticked counts)

### HX1.1 (branch hx1-1)
- `scripts/debt_check.py`: `--area`, `--allow`, `--summary`, `--self-test`. Destinations = section 2 list; `R6b` / `H9` / `R5d` /
  `R5e` / `PK` take sub-row ids (`H9.2`). `--area all` = the literal `all` tag. After HX1.1: 1083 open of 1687 (all areas).
- Cross-cutting tags: 111 open -> 16 ticked, 17 moved (P2 / R8.8 / `user call`), 78 re-tagged to the owning area
  (13 with an `(HX1.1: ..)` note on what ran). `--area all,tests,test,perf,bench,process,H1` exit 0.
- New tag `phase-end` = rows HX1.8 owns (G5 / G6 / G9 rows, perf-gate re-record L150 / L593): L102, L719, L1397 + the
  HX1.1 perf-gate line. Plan call 1 applied: L412 + L525 -> H4.2c, ROADMAP H4.2c marked G1 gate.
- phase_end `-Only A1,A2,A3,B0,B1,B,B2` on hx1-1 (= r6a-9e3 + this doc), logs `C:\repos\tmp\hx1-1\` (summary in
  `phase_end.out`): G3 Win Debug 141/142 (doc-links: dead `:33,41` link in this doc, fixed), G3 Win Release 142/142,
  G4 Linux Debug 124/134, G10 TSan 121/134 (0 TSan reports), Linux Release 125/134, libFuzzer 32/32 jobs 0 crashes,
  incremental fuzz 500 seq 0 failed. 13 failure classes -> the "HX1.1 phase_end on tip" section of the debt doc,
  each tagged with the owning area (tooling, modules, atomics, layout, generics, std, runtime, link, phase-end, borrow, lsp).
- Flakes rerun 3x alone, all pass: L196 + L202 ticked (also green in both G3 runs under load); L239 kept (borrow),
  L1308 kept (lsp: same class failed lsp-2 / lsp-3 under G10 / Linux Release).
- Linux-only rows ticked / noted from G4 where the ctest ran unskipped: L1369 ticked; L1374, L1405, L1591, L1615, L1632
  noted. Interop twin rows (L508, L520, L522) not ticked: c-*-twins run in 0.2 s on Linux (harness may skip) -> HX1.5.

### HX1.6 (branch hx1-6, lane C)
- Fixes, each with a test; RED = fails on the base binary (C:\repos\tmp\hx1-6\old, d8c3ec30):
  - shrink_to_fit: failure keeps the block; Failing(Counting) case in test_std_arraylist_ops.
  - Arena: align > 16 carved from a fresh chunk (test_std_arena_chunks A5 / A8, RED 11 != 42); free_until asserts on
    a bad header; D860 marker test rejects `S<Arena>` / `X<Arena>` (E0863).
  - runtime alloc: Linux posix_memalign; Windows ASan poisons the over-align slack; ASan-only size / align check on free
    (P0009). test_sanitizers SLACK / BAD_FREE cases, RED on old Windows.
  - Linux panic exits 3 (`_exit(3)`), test_std_thread_panic_serialized; RED on old Linux (-6).
  - DROP_SLOT: D-C329 (call 8). Env / path size loops capped (GROW_TRIES 16); race documented in the std::env header.
  - Verbatim `push` resolves `.` / `..` / roots: nine path vectors, RED on old.
  - Win32 info buffers 8-aligned: test_fs_win32_buffers_aligned (IR allocas), RED on old (`alloca [52 x i8]`).
  - `--test` runner sets POSIX args (D-C330): test_test_env_args, RED on old Linux (P0009 abort).
  - Cell O2 exploit in test_cell: returns 1 with the GE.1b branch of abi.cpp disabled, 42 now.
  - Nits: checker enum trait fixpoint follows linear_root; test_ref_enum_rules linear rows.
- Matrices: test_std_slice_split_mut_matrix (noncopyable + drop, zero-size, empty; O0 / O2 / ASan; shared twins),
  test_std_map_model_diff (6 seeded 3000-op walks vs an array model + try_* Failing sweep k 0..7), Shared / Weak Share
  rejections. Linux leg (WSL): 80 of 82 std / io / fs / path / env / cell tests green, 1 skip (Win32 only), 1 known
  (L1781 host clang, -> user call). Linux sanitize-address green.
- Debt: `debt_check --area std,runtime,interior,io,std-io` exit 0 (87 lines): 21 ticked, 59 moved (HX2 25, R6b 14,
  N 10, P2 5, R8.8 3, H9.1a 1, user call 1), 2 new rows (GROW_TRIES race test -> HX2, two `&mut` through two split parts
  = E0202 -> GE.3). std-map L1651 / L1692 moved to HX2 with the sweep / model-diff notes.

### HX1.2 (branch hx1-2)
Line numbers = the debt doc on the hx1-1 tip (plan numbers +8 below L218, +16 above). Old binary = hx1-1 tip build.
- RED `debt_check.py --area ""` (empty list): old script checked every area (exit 1, "1084 open of 1704"), now a
  usage error, exit 2, self-test row.
- RED L1613 (D1000) `test_ref_struct_carried_loan_uses`: old binary 5 / 5 rejects accepted (drop, drop through
  `break`, `peek(&t)`, `poke(&mut t)`, `t.poke()` while `p = &mut *t.r` lives; drop shape ran, exit 3); now E0202
  (drop: note naming the destructor). Accept run exit 23 at O0 + O2, RECHECK too.
- RED L1625 (D1001) `test_std_slice_split_mut` anchor live / anchor after block: old accepted (rc 0), now E0202.
- RED L701 (D1002) `test_sparse_oracle_verify_fault`: old binary no E9000 (unknown fault = off), now E9000
  "differs from the dense oracle".
- RED L625: FAULT=static_m `test_static_defs` E9000 "static defs miss" (existing hook) + mutant below.
- RED L211 mutant (drop `Expr::Dereference` from StaticDefs reach): `test_borrow_harness -k test_static_defs`
  deref_result / field_result E9000 "static defs miss symbol 0"; tip green.
- RED L1495 mutant (drop `shipped_std` from `fresh_loan`): `test_std_arena_fresh_loans` FAIL; tip green. Fuzz
  shapes part -> HX1.3.
- Found by G3 under CROSSCHECK (main + hx1-1 binaries too, 22 / 143 ctests failed, 811 E9000 lines, all "static
  defs miss symbol"): a write through a reborrow of a `&mut` parameter's referent (`let n = &mut *e; *n = 1;`,
  `&mut e.n`, `match e` bindings) writes the parameter's root, absent from the Steensgaard slot class. Main fixed the
  class meanwhile (e2b7cdd9); 48e711f1 keeps the shapes; RED `test_static_defs` param_reborrow / param_field /
  param_match: old binary 6 / 6 subtests E9000, tip green. G3 rerun: 811 -> 10 E9000 lines, two more classes
  (`for (x in &mut b)` view = Subslice took the pointee class; raw-pointer reborrow roots at the pointer) fixed
  79e3e321, RED view_for / raw_reborrow old 4 / 4 E9000; the failing conformance tests pass under CROSSCHECK.
  Rest of that run = timing / timeouts under CROSSCHECK (oracle doubles work; debt sp6j slice 2 row), the 60 min
  gate cap hit.
- L162 fixed (sizing before `compute_liveness`, index guard): no user shape throws there, so no RED test.
- Re-checks (no bug found, guard test `test_sparse_ref_struct_seams`, old binary passes too): L165, L168, L187, L190
  ticked; L186 field site now shown firing (`test_sparse_holder_index_fault` field), reinstate / join_deferred
  still unreachable -> HX2. L1602 comment added.
- Triage (debt_check `--area borrow`): 138 -> 126 open of 182 (128 of 186 after the rebase on main); 12 ticked, 26 meter / perf rows -> P2,
  17 slow-tier / model / corpus rows -> HX1.3, 16 precision / leftover sp* rows -> HX2.
### HX1.7 (branch hx1-7, lane C)
- Fixes, each with a test; RED = fails on the base binary (`C:\repos\tmp\hx1-7\old`, 902a9cca) or a mutated build:
  - `@build::embed` handle re-check + hard links refused (D-C331, call 13): race seam test + link test, both RED on old.
  - bind-c `--confine` at generation time: c-import race seam case RED on old.
  - ASan runtime check reads only the sanitizer set; `libraries = []` keeps the lock digest; locked-path ENAMETOOLONG
    test on every host; runtime/panic.c libFuzzer probe ELF only (macOS fuzz run -> H9 row).
  - New libFuzzer target `crux-fuzz-config` (manifest, lock, c-import lock, formatter config, source plan). Found four
    bugs, each a seed RED on the old fuzz binary: toml++ `UNREACHABLE` on U+FB76..U+FEFE (PATCHES.md #2), toml++
    `e=[}` assert = `__assume` in Release (PATCHES.md #3), toml++ date-time rescan past a terminator
    (`v=3333-02-84 2`, PATCHES.md #4), manifest path segment > NAME_MAX threw `filesystem_error`
    (now PKG0001 / PKG0002). toml++ asserts abort in CRUX_FUZZ builds so libFuzzer keeps the input.
  - test_embed ran red on Linux (exit byte, POSIX absolute message): fixed, found by the G4 leg.
- RED proofs (mutated builds, restored after): ergonomics runner (natural.cx flipped -> `FAIL ecs_two_stores`; wrong
  code -> `FAIL asset_cache`); int128 guard order after the division -> regex FAIL sd / sm / ud / um; Linux int128.a
  dropped from the link -> nm list differs; D833 loop off -> layout test `1 != 2`; E0120 / E0121 / E0122 / E0804
  guards off -> 13 failures; debug-level CGU key field off -> `0 not greater than 0`; input-manifest level off ->
  `True is not false`. IS1 A2 prune off still passes 300 sequences + the new lib-bound shape -> HX2 (needs ASan LSP).
- Fuzz, Linux ASan + UBSan: fuzz_lsp 1 h 8 jobs 230625 execs, fuzz_symbolize 1 h 4 jobs 21480076 execs,
  crux-fuzz-config 1 h 8 jobs 6822087 execs (after PATCHES.md #4); 0 crashes (2 timeouts under host load ran
  11-15 ms alone). D96 28.2M count not reached (lsp ~64, config ~240 exec/s per job) -> HX2 rows.
  Windows libFuzzer: static-CRT build links, config / lsp targets exit 3 on the first input, cause open -> HX2 (L141).
- Debt: areas of the brief + security rows exit 0: 11 ticked, 345 moved (HX3 302 polish per call 3, HX2 39, H9 4
  incl. vendor aarch64), 2 new rows (macOS fuzz run -> H9, config fuzz count -> HX2).
- Checks: G4 leg (Linux Debug: target-model, embed, c-import, fuzz-replay-*, lsp*, ergonomics-corpus + targeted
  test_project / test_compiler), G11 PASS, hello --release 114688 bytes = base.

### HX1.3 (branch hx1-3)
Old binary = hx1-3 base (d0da905d) build.
- HX1.2 nits: duplicate D1000 row removed; pre-rebase hashes in this doc + the debt doc mapped to main hashes.
- RED `test_ref_struct_field_overwrite_drop` (soundness nit): a field / nested-field overwrite of a drop-reading ref
  struct (`t.r = ..`, `o.i.r = ..`, holder inside a struct) drops the old value, now a carried-loan use (D1000) ->
  E0202 under a live `&mut *t.r`; old binary accepted 3 / 4 rejects. Referent overwrite (`*q = ..`) was already E0204
  (DF.2 same-loan store). Accept case exit 51 at O0 + O2, RECHECK too. Overwrite of a moved-out field skips it.
- Seeds (`seeds.py`, recorded verdicts): RS1-RS7 ref struct fields + `&R` two-level loans, SN1-SN6 store_through
  (Slice / SliceMut / nested), MS1-MS4 move_restore, CL1-CL9 closures (`&mut` reborrow, by-copy `&T`, nested, `&Fn`,
  own `FnOnce`), SP1-SP3 / SV1-SV3 split items + StringView loans, A10 / A10b / A11 arena (getter, loop).
- Generator (`gen.py` + `model.py`): nested view fields (OView / OMView), SliceMut view field (SMView) through
  viewof / store_through / move_restore, closures over `&i32` / `&mut i32` params (own rng streams, old seeds
  byte-identical). `borrow_shapes.matrix_shapes`: ref_fields / closures / splits / views, each with a reject twin,
  in the borrow_diff shapes corpus.
- Model slow tier 20k: unsound 0, invalid 0, imprecise 31 -> 24, over_strict 28 -> 22 (agree 5036 accept / 14918
  reject). borrow-diff slow --oracle: hard 0, soft 0, expected 4 (budget), 18432 replays.
- CROSSCHECK: borrow-diff slow (20294 programs, 168518 bodies: model + seeds + examples + shapes + budget) with
  CRUX_INTERNAL_SPARSE_CROSSCHECK=1 on the candidate: hard 0, soft 0, 0 E9000. G3 full ctest under CROSSCHECK (60 min
  cap hit at 120 / 144): 0 borrow E9000; 4 fails = timing / scale bounds (chain_pools, nested-loops budget,
  borrow-scaling widematch, type_aliases timeout) + sanitize-address slack: the known CROSSCHECK work-doubling class.
- libFuzzer borrowdiff (Linux, ASan, sparse vs dense oracle): 8 jobs, 4 h cap (D1003), >= 163k runs, 0 crashes,
  0 differential aborts; 15 slow-unit artifacts only.
- `borrow_diff.py` stale-log unlink retries WinError 32 (L1589).
- Triage `debt_check --area borrow`: 129 -> 0 open of 192; 17 ticked (seeds / generator / runs above, 3 stale sp5
  Shadow rows), 80 moved -> HX2 (precision, leftover sp* / DF.3 / stale-step rows, 6 with the slow-tier part done),
  27 -> P2 (meter / perf), 5 -> GE.3 (ref struct ergonomics, call 4). New rows -> HX2: chained split precision, A10b
  getter create precision, generator stream gaps, D1003 fuzz run count, field-overwrite drop precision.
- Known imprecision (seed FO1, recorded E0202): the field-overwrite drop (`h.g = G{..}`) uses ALL loans of the root
  local (the Value has no per-field loans), so a reborrow of a sibling field (`let p = &mut *h.k; h.g = ..; *p = 3`)
  is E0202 where the pre-HX1.3 build accepted it (sound, only imprecise; the note blames the destructor). Narrowing
  needs per-field loan sets in `Value` -> HX2 precision row.

### HX1.4 (branch hx1-4)
Plan line numbers -> debt doc on main d1b93001: L22 -> L30, L300 -> L324, L398 -> L422, L418 / L1391 -> L443,
L581 / L1587 -> L627, L1068 -> L1114, L1358 -> L1404, L1372 -> L1418, L1442 -> L1488, L1444 -> L1490, L1453 -> L1499,
L1473 -> L1519, L801 -> L847. Old binary = d1b93001 build unless named.
- RED L627 `test_l1_inclusive_range_at_type_max`: old P0001 integer overflow (exit 3), now 42 (c29c015c).
- L324 `test_operator_index_mut_own_generics`: E0413 at the conformance already rules the arity mismatch out, so the
  silent skip is now an internal error; no user shape reaches it (old binary passes too). Link run pinned (L1433).
- RED L422 (1) `test_params_rejections` `f(&mut [1, 2])`: old accepted (0 diagnostics), now E0102 naming the shared
  view (55f64c36). R5.8 pass-through matrix `test_params_pass_through_matrix` (field / call-result / SliceMut / `&arr`
  / packed / empty, O0 + O2): old green (pin).
- RED L443 / L1392 `test_generic_instance_recheck_std_unit`: old dropped the std-unit instance E9000 (no
  diagnostic), now reported; std instances rechecked under RECHECK (e259df9c).
- L30 (L22) `test_atomic_e0860_forming_matrix`: E0860 already fired per instance on every forming path (old green);
  kept the per-instance rule, the matrix pins every forming path.
- RED L1418 (L1372) `test_linear_parameter_admission_in_types`: old accepted a linear arg to a plain `<T>` in a
  written type (exit 0 == 0), now E0102 (7119b32e).
- L1499 (L1453) `test_closure_parameter_flow_rules`: raw writes / flows of an Fn-bounded F pinned (old green);
  policy = call 15 (D911).
- RED L1490 (L1444) `test_generic_view_from_fixed_array`: old E0102 "does not fit SliceMut<T>", now binds (95e4de68).
- RED L1488 (L1442) `test_owned_closure_in_container`: old "binding 'h' is not callable"; plus a soundness hole the
  matrix found: a borrowing closure literal in an `own FnMut` array slot was accepted (check rc 0, run exit 127 =
  garbage vtable + free of a stack env), now E0102 "found a closure that borrows its captures" (bddab78c).
- RED DF.1a L441 `test_new_closure_into_optional_owner`: old E0100 "unknown type '$closure0'" for `new fn` into an
  `(own FnMut)?` local / slot / argument, now runs (e1d61df8).
- RED L791 `test_char_literal_is_not_an_array_length`: old folded `'a'` as 97 (`i32[97] = [0; 'a']` accepted), now
  E0102 (fdea95ba).
- RED L13 / L16 `test_static_symbol_import_and_moves`: old E0110 on `import m::NAME` of a static, and `let p = X` of a
  droppable static accepted (rc 0); now imports, E0205 on copy / move out (8734b1c9).
- RED L1114 (c5 nit): pre-b33703b7 binary fails `test_generic_type_impls` "bare target in impl". RED L1404 (d1):
  pre-25a9179c fails 4 / 4 `test_interface_reference_*`. RED L1519 (R4-1 s1): pre-d1b105d9 fails 5 / 5
  `test_static_interface_*`. RED L847 (linear scan, `[a < b, ..]` of n elements): old n=4000 13.0 s, n=16000 202.6 s
  (quadratic); new 0.19 s / 0.61 s. Differential part -> HX2.
- Matrices (pins; old binary green unless above): fn pointers `test_fn_pointer_forming_matrix` (forming paths + the
  E0901 refusals of L282), `$"` handlers `test_fmt_handler_forms_matrix` (generic body, closure, loop),
  if-let / guards `test_if_let_and_guard_flow_matrix` (borrow + move flow), range-for `test_l1_for_forms_matrix` (iter / iter_mut / `&mut` param / break values; old P0001 at
  the type-max row only), statics as above.
- Matrix findings moved: fn pointer `==` (E0102) = call 17 (D913); `Buffer.over(..).try_write($"..")` E0100
  "unknown function" -> HX3; `for (x in l)` over `l: &mut ArrayList` iterates shared -> HX2; `T: Iterator` loops
  E0102 -> N.
- Instance clone guard (L878 / L880): `static_assert` size pins on Expr / Stmt / Function in
  `src/codegen/instances.cpp`, MSVC Debug x64 only = call 16 (D912).
- Triage (`debt_check.py` on the 22 HX1.4 tags): 297 -> 0 open of 417; 29 ticked, 160 -> HX2 (test rigor / precision),
  58 -> HX3 (wording, spans, tooling), 40 -> N (features refused cleanly), 4 -> P2, 4 -> H4.4 (ARM / macOS hosts),
  2 -> user call (D913 fn pointer equality, D914 AllocRef split).
- Gates (rebased tip): G3 141 / 144, the 3 fails rerun alone green (sanitize-address load; conformance /
  ir-sink-equivalence hit a half-edited test_cache_invalidation, fixed 6f642bfc) + test_raw_memory_forget_linear
  (L1418 made its plain `<T>` wrappers illegal; wrappers now `<linear T>`, 46162777). Linux (WSL Debug build)
  17 / 17 HX1.4 tests OK. Full recheck sweep: 5 E9000 lines, all std `replace<ref T>` / `main$present`
  instances the recheck now reaches (std-unit errors were dropped before) -> HX2 debt rows; not 0.

### HX1.5 (branch hx1-5)
Plan line numbers -> debt doc on main 5d9b1be5: L292 -> L339, L528 / L529 -> L620-L622 (lang), L521 -> L613,
L524 / L533 -> L616 / L626, L1644 -> L1940, L1319 -> L1505, L1504 -> L1504, L227 -> L266, L1266 -> L1437,
L508 / L519 -> L600 / L611, L229 / L233 -> L268 / L272, L249 -> L288, L576 -> L678, L976-L978 -> L1134 / L1139,
L974 -> L1131. Old binary = 5d9b1be5 build unless named.
- RED L339 `test_native_bool_through_an_alias_at_the_c_boundary`: old accepted 7 / 7 alias / qualified `bool`
  spellings at the C boundary (rc 0), now E0609 (a4b4a8e0).
- RED L621 / L622 `test_c_enum_and_opaque`: old accepted an unused `300` on a `u8` c enum, `-1` on `u16`, and `*p`
  of an opaque pointee as value + place; now E0501 at the declaration / E0607; `type H = Op; H*` binds (e797f5e7).
- RED L620 `test_c_enum_opaque_matrix`: `let q: E? = E.a;` / `.b` gave E0102 "expected main::E?, found main::E" on
  old and tip; the c enum constant path now leaves an expected optional to the wrap (8288576f). Matrix: E8 / E16 /
  Ei / E64 + opaque alias in c struct fields, arrays, optionals, generics, export C signature.
- RED L1505 `test_distinct_types`: old accepted `fn Id.from_repr` and `fn K.from_raw` (2 / 2), never callable; now
  E0101 = call 20 (D916, a6c950c9). Directive-before-`distinct` wording + L1504 const-eval -> HX3.
- RED L1437: pre-H3.1a binary 0f9a37ae gives E0901 x18 / E0003 x3 on the 21 E0801-E0803 registry rows; tip 0 / 21.
- L613 `test_sysv_record_leaves_all_classed` (2485eaa7), L616 `test_c_pointer_callee_per_pointer_type` (efcea64e):
  pins (old green); `logic_error` throws -> asserts, callee cache keyed by pointer type text. L626 stale: `Phases`
  is built per `run_phases`, `signatures()` once per Phases, so no re-run declare pass shares the E0611 map.
- L1940 reverted: the HX1.5 refusal of `memory::copy` of a borrow-holding element broke
  `test_store_into_mut_param` (SA.12 `put<ref T>`, seen first on G4) and was dropped before merge = call 19 (D915).
- L611 twins (5d6e29fe): 11 c-struct-twins shapes (pointer fields, f32 + bitfield, 2-D arrays, i128 unions), O0 + O2
  run, IR vs clang on windows-x64 / linux-x64 / macos-x64; 95 shapes total.
- Matrices (pins, old green unless above): Uninit in struct field / generic / enum payload / array and bitfield
  record in struct / array / `Gen<Bf>` / `Bf?` / enum payload / packed c struct + struct (68f05ff4); GPU fixtures
  +6 (f64 arrays std140 / std430, i16 / u16 / i16vec2, packed, field / record `@layout::align`; ee8a36d0, packed
  rule = call 22, D918); ZST pointee unsafe checks `test_unsafe_checks_zst_pointee` (f56fd8f6); C string literals
  in `$"` holes + text-only positions `test_c_string_literal_positions` (6093df70; fmt-cx formats the hole program
  and `--check` passes, by hand).
- L2045 fixed (e0aa81ab): the duplicate-span registry row picks the host OS (Linux dropped the `"windows"` pair).
- G1 risk list: bitfield codegen ~1.17x clang (call 21, D917) -> P2; nullable pointer / fn-pointer c struct fields
  (L618 / L1763 / L1782) -> H4.2c; c enum bitfields refused E0842 -> N.
- Triage (`debt_check.py --area abi,bind-c,layout,unsafe,raw-memory,c-strings,interop,view,lowering`):
  155 -> 0 open of 240; 21 ticked, 44 -> HX2 (test rigor), 25 -> HX3 (wording, LSP, tooling), 24 -> R6b
  (bind-c breadth), 22 -> N (features refused cleanly), 9 -> H9 (macOS / AArch64 legs), 7 -> P2, 3 -> H4.2c; lang
  L620 ticked, L621 / L622 noted.
- Gates: G6 PASS. G4 (Linux Debug, pre-drop tip) 129 / 137: all 6 c-*-twins + c-abi-ir + project-tool pass;
  fails = HX1.1 known classes (fmt-cx x4 mirror git, link-size, perf-gate, conformance / ir-sink rows already
  filed) + test_store_into_mut_param (L1940 drop) + the L2045 row (fixed). G5 with CRUX_INTERNAL_SINK_CHECK=1 vs a
  5d9b1be5 snapshot of the r4a8 corpus: 2764 IR files identical. hello --release 156672 B = main. Exit G1 / G8 / G2
  on the final tip.
