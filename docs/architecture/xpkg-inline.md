# Cross-package inlining (G0.3)

Status: design, 2026-12-08. Owner: cairn. Feeds: sql-split §13 (drivers leave std).
Evidence dir (kept): `C:/repos/tmp/g03/` (bench src, exes, disasm).

## 1. Problem

User rule: crossing package boundary → no perf loss. SQL split moves pg/mysql/mssql out of std → their
cross-module calls change budget class. Question: does cairn inline pkg A `pub fn` into pkg B in release?

Answer: **partly**. Copy model inlines small callees across units. A package boundary is the same as a
module boundary, except for std. std callee ≤700 B, every other callee ≤192 B. Bigger → external call → LLVM sees
nothing. ~530 driver fns (193–700 B) lose eligibility when they leave std.

## 2. Findings

### 2.1 How code is compiled today

- One `cruxc build` per `crux build` → root pkg + deps + std from source, one lld-link
  (`crux build --release -v`: `cgus=45/45`, single `lld-link staging/cgu-*.o`).
- Release default = opt 2, lto off (`src/project_main.cpp:2834-2843`; manifest `lto = "off"|"thin"`
  `src/project.cpp:944-952`).
- O2 partition = 1 CGU per unit, 64 KB buckets (`src/codegen/cgu.cpp:228-332`, bucket const `:13`).
  Optimized in parallel (`src/main.cpp:3054`, `src/codegen/pool.hpp:56-83`).
  `CRUX_INTERNAL_O2_CGUS=whole` → 1 CGU, serial (`cgu.cpp:83-90, 188-218`).
- Cross-unit inline = "copy" model (D-P2.30). Callee body lowered as `internal` copy in caller CGU
  (`src/lowering/module.cpp:413-416, 428-452`; linkage `:459-484`, AE rejected `:461-465`).
  Enabled only opt≥2 module mode (`cgu.cpp:107-118`).
- Thresholds = source bytes of span (`module.cpp:761-763`), `small()` `module.cpp:751-759`, budget
  `src/codegen/cgu.hpp:26-40`: std 700 B depth 6; user 192 B depth 3; explicit `inline` 4096 B;
  per CGU 64 clones / 16384 B. Over budget → `signature(f)` = external call (`module.cpp:532-585`).
  Constexpr, no override.
- Only package-sensitive bit = `Unit::shipped_std` (`src/crux.hpp:2700-2703`, set `src/modules.cpp:1312,1734`).
- Generics: monomorphized, but instances live in owner shard CGUs with `hidden` linkage
  (`cgu.hpp:110-118`, `module.cpp:475-482`, placement `cgu.cpp:340-344`). Caller gets copy only if small.
  Non-capturing closure → fn ptr → shared instance calls it indirectly.
- `--lto=thin` = **full LTO**, mislabeled. Bitcode via `LLVMWriteBitcodeToMemoryBuffer` with no summary index
  (`src/codegen/emit.cpp:596,615-620`). Code admits it (`src/codegen/lto.cpp:40-43`). lld `-lldsavetemps` →
  only `x.exe.0.*` regular-LTO task files, ThinLTO cache empty.
- Cache: `copy_key` folds the **whole provider unit input** per copied callee
  (`src/build_cache.cpp:868-911`, `:895`). Edit anywhere in unit → every CGU that copied from it rebuilds.
  Copies record MAC'd, `crux-cgu-copies 1` (`build_cache.cpp:1068-1110`).
- Dev-shared deps only at O0 (`src/noop.cpp:554-572`). std cache global (`src/stdlib_cache.cpp:589-604`).

### 2.2 Inlining test (bench `C:/repos/tmp/g03/{pa,app}`)

pa = path dep. `local` = same pkg, other module. `_m` = same module. Call relocs in main CGU obj (module mode):

| case | pkg→pkg | same pkg other module | std→user |
|---|---|---|---|
| accessor `get_x` 61 B | inlined | inlined | — |
| 30-line loop `scan_mix` 793 B | **call** | **call** | — |
| generic `scan_mix_g<F>` 817 B | call + `callq *%rsi`/elem | same | — |
| dyn `&Source.value_at` | `callq *(%rdi)` all modes (expected) | same | — |
| `utf8::validate` 345 B, SipHash13 | — | — | inlined |
| `StringView.trim_end` ~905 B | — | — | **call** |

Bench µs, min of 15, contended host → ratios only:

| bench | module | lto=thin(full) | whole CGU |
|---|---|---|---|
| scan_m (same module) | 110537 | 128548 | 107071 |
| scan_l (other module) | 161177 | 131531 | 129781 |
| scan_p (other pkg) | 147556 | 121742 | 121478 |
| gen_l | 201271 | 126234 | 120414 |
| gen_p | 240079 | 103948 | 113458 |
| std_trim | 38571 | 31842 | 26050 |
| get_x / dyn | ≈5–6k / ≈17–23k all modes | | |

- Rerun module: scan_m 88107, scan_p 117699 → cross-unit helper **1.34x** slower, stable across both runs.
- Explicit `inline` on pa fns: scan_p 88209 (= scan_m), gen_p 99268. But std_sip 62672 → **560437
  (8.9x)**: CGU budget exhausted → `std::hash::rotl` (72 B) became external call in SipHash round
  (reloc `main$b_std_sip → crux_fn_std.hash$rotl`). **Budget cliff, latent bug today.**

### 2.3 Build time (veyl `hello_crux`, 410 CGUs, `CLYNX_STD_CACHE=off`, ms)

| | module | thin(full) | whole |
|---|---|---|---|
| clean | 3951 / 4592 | 14073 / 15370 | 15757 / 15297 |
| noop | 234 | 248 | 236 |
| edit small copied fn | 2462 (5/410 CGUs) | 13199 | 17443 |
| edit large body | 2773 | 16204 | 13287 |
| revert | 2305–2846 | 13080–16662 | 1224–1992 (hit) |

## 3. Options

| option | perf | build clean / incr | cache |
|---|---|---|---|
| a. status quo + user `inline` | fixes marked fn; cliff risk (8.9x seen) | ≈0 | unchanged |
| b. raise all thresholds | user code too; 4 KB tried → 100k cold 48.1 s vs 2.2 s (fast-builds-p2.md:585-625) | bad | copy fan-out on every edit |
| c. **copy model v2** (stable-origin class + loop-hot + fair budget + per-fn keys) | restores std-level for deps; loop helpers ≈ same-module | ≈ std today; incr better (per-fn keys) | key change, bump |
| d. `available_externally` | measured 1.10–1.19x worse than internal (D-P2.30) | — | rejected before |
| e. always-on `--lto=thin` (= full) | best kernels | **3.4x clean, 5–6x incr** | 1 serial job |
| f. true ThinLTO | ≈ e perf, parallel | unknown; needs C++ shim (LLVM-C has no summary writer) | lld cache |
| g. whole CGU / `dist` profile | best | 3.5x clean, serial | per-build |
| h. Rust-style exported bodies | = what the copy model already is; packages compile from source | — | — |
| i. generic `R: ColReader` in std sql (library) | devirt + inline dyn path | mono cost | n/a, sql-split call |

## 4. Approach: option c (copy model v2)

1. **Stable-origin class.** Callee unit `package_id != root` (std + every dep) → std budget 700 B / depth 6.
   Root pkg keeps 192 B / 3 (edit-hot, copy invalidation expensive). Moved drivers get the same copy policy
   they had inside std → zero regression vs pre-split, zero extra build cost vs pre-split.
   **A3: dep budget parked at root (C1)**; class machinery shipped, std / dep / root thresholds apart.
   Seam: `small()` `module.cpp:751-759`, depth check `:532-585`, Unit fields `crux.hpp:2700-2703`.
2. **Loop-hot copies.** Callee called inside a loop body anywhere in the CGU → may copy up to 2048 B,
   depth 1 only (its own callees use normal rules) → no 4 KB transitive blowup. Pre-pass collects
   loop-called names per CGU, `resolve` consults the set (`module.cpp:528-540`; resolve is per name, not per
   call site; loop tracking `src/lowering/statements.cpp:740`).
3. **Fair budget.** Callee ≤128 B → exempt from clone/byte caps. Explicit-inline + loop-hot copies draw
   from a separate pool → can never starve tiny ones. Fixes rotl cliff. Seam `cgu.hpp:26-40`, `module.cpp:532-585`.
4. **Per-fn copy key.** `copy_key` folds callee body-closure digest (body + transitively copied private fns
   + referenced signatures) instead of `inputs(*from)` (`build_cache.cpp:895`). Copies record carries the
   per-callee digest → `crux-cgu-copies 2`.
5. **Rename `--lto=thin` → `--lto=full`.** `thin` accepted as alias plus warning "thin is full LTO;
   renamed". Seam `project_main.cpp:2834-2843, 3029-3034`, `project.cpp:944-952`, `main.cpp:1118-1127`.

Dyn `&I`: no compiler change. `typed_cell_value(&ColReader)` is dyn both before and after the split →
no split regression. Faster path = option i, owned by sql-split.

### Open calls (default taken)

- C1 **parked**: blanket dep budget measured +8.7% IR / +16% obj CPU on veyl vs base; drivers leaving std get
  `inline` on measured-hot fns (explicit pool, A2) instead; revisit with A5 per-fn keys + quiet-host measure.
  A3 keeps the class machinery (`CopyOrigin` std / dep / root, `cgu.hpp`): `dep_callee_max_bytes` = 192,
  depth 3 = root. Was: stable class covers path deps too (700 B / 6).
- C2 loop-hot cap 2048 B depth 1 (default). Alt 1024. Gate decides: must hold build budget.
- C3 tiny exempt ≤128 B (default). Covers rotl-class helpers. **A2 took 96 B**: veyl hello_crux clean
  (410 CGUs) at 128 → fns lowered +17 %, IR instrs +9.5 %, obj-gen CPU +12 % (fails +5 % build gate);
  96 → +7 % / +4.7 %; 80 → +6 % / +4.0 %. Wall A/B unreadable on shared host (noise > 20 %).
- C4 no always-on LTO for release (default; measured 3.4x / 5x). `full` stays opt-in.
- C5 fn address of a copied fn → always the external symbol; copies serve direct calls only (default,
  keeps ptr identity). Verify existing behavior in step A3. **A3 found**: old = copy address (each CGU
  holding a copy got its own pointer). Fixed: optional copy emitted as `<sym>.copy` (internal),
  `fn(..)` pointer → original `<sym>` (`Backend::function_pointer`). Private fns (must-copy, no
  external symbol) still per CGU; == on fn ptrs stays E0102 anyway. Thunks cloned from a callee
  (fn-ptr thunk, FnOnce once-thunk) clear `symbol` → never alias the `.copy` (veyl hello_crux ICE).
- C6 generic placement + true ThinLTO → phase B, not A (not package-boundary specific: gen_l slow too).

## 5. File map

| file | change |
|---|---|
| `src/codegen/cgu.hpp:26-40` | budget: stable class, loop-hot cap, tiny exempt, separate pools |
| `src/lowering/module.cpp:528-585, 745-801` | class pick by `package_id`; loop-hot set lookup; pool accounting |
| `src/lowering/statements.cpp` (~740) / new pre-pass | collect loop-called callee names per CGU |
| `src/build_cache.cpp:868-911, 1068-1110`; `.hpp:116-126` | per-fn copy key; copies record v2 |
| `src/build_cache.cpp:654` | `crux-cgu-18` → `19` |
| `src/project_main.cpp`, `src/project.cpp`, `src/main.cpp` | `full` name + `thin` alias |
| `benchmarks/xpkg_inline/{pa,app}` | new runtime bench (from g03) |
| `tests/test_project.py`, `tests/test_compiler.py` | asm guards, semantics, cache tests |
| `docs/manual/02-toolchain.md` | lto naming, inline policy note |

## 6. Steps (phase A, 7)

- A1 `[S]` Commit g03 bench as `benchmarks/xpkg_inline`. Add obj-guard test helper: release build `-v` → find
  main CGU obj → `llvm-nm` → assert no `U` for named callee. Add guards for scan_p, rotl-under-explicit-inline,
  driver-shaped 500 B dep fn. Mark xfail.
  Check: guards fail on current cruxc (shown). Bench runs.
- A2 `[O]` Fair budget (approach 3). Check: rotl guard passes. std_sip with pa `inline` ≤1.05x of baseline sip.
  `test_release_body_edit_rebuilds_the_callers_copy` green.
- A3 `[O]` Stable-origin class (approach 1). Check: 500 B dep guard passes. Semantics tests pass:
  fn ptr equal across CGUs, module static shared via copied fn, panic location = dep file:line, `export`
  fn never copied (`copyable` `module.cpp:745-748`). veyl clean ≤ baseline +5 %.
- A4 `[O]` Loop-hot copies (approach 2). Check: scan_p guard passes. Bench scan_p/scan_m ≤1.05.
  `benchmark_builds.py` 100k O2 clean + incr within budgets.json.
- A5 `[O]` Per-fn copy key + copies v2 + key bumps (approach 4). Security review here. Check: test "edit an
  uncopied fn in the provider unit → caller CGU cache hit" fails on old code, passes on new.
  `incremental_fuzz.py --release --generic` 500 seq clean. Tampered or oversized copies record → rebuild,
  no crash.
- A6 `[S]` `--lto=full` + `thin` alias + warning; manifest accepts both; doc. Check: both spellings build,
  same lto cache key. Warning text asserted.
- A7 `[S]` Phase gate: section 7 commands, numbers into implementation notes, toolchain manual.
  Check: all gates PASS on a quiet host (`--wait-idle`).

### Phase B (follow-up, separate doc section when started)

- B1 `[O]` generic instance sole-user placement (instance `internal` in its only using CGU).
- B2 `[O]` loop-hot copies of multi-user generic instances + closure-arg specialization (gen_p 2.1x).
- B3 `[O]` true ThinLTO spike: C++ shim calling `buildModuleSummaryIndex` + `WriteBitcodeToFile` with
  summary, loaded beside LLVM-C.dll. Measure vs `full`. Keep only if incr <2x module.
- B4 `[S]` optional `[profile.dist]` = whole CGU (opt-in, ship builds).

## 7. Verification

Perf A/B (paired, same host minute, min of 15):
    crux build --manifest-path benchmarks/xpkg_inline/app/crux.toml --release --offline
    for i in $(seq 1 15); do app.exe; done | awk '{if(!($1 in m)||$2<m[$1])m[$1]=$2} END{for(k in m)print k,m[k]}'
Gates: scan_p/scan_m ≤1.05; std_* ≤1.05 vs baseline; get_x, dyn unchanged. sql-split B5: `sql_remote`
A/B pre-split std vs split drivers ≤1.03.

Build A/B:
    python scripts/benchmark_builds.py --crux <new>/crux.exe --baseline-crux <old>/crux.exe \
      --work C:/repos/tmp/xpkg/bb --sizes 10k,100k --opts O2 --budgets --wait-idle 20
    CLYNX_STD_CACHE=off crux build --manifest-path C:/repos/veyl/examples/samples/hello_crux/crux.toml --release --offline -v
      (clean: rm -rf .crux first; incr: edit src/core/clock.cx `/ 1000`→`/ 1001`, then revert)
Gates: clean + incr ≤ baseline +5 %, noop unchanged.

Semantics: `incremental_fuzz.py --crux <new> --work C:/repos/tmp/xpkg/fz --release --generic --sequences 500`;
full `tests/test_compiler.py` + `tests/test_project.py`; A3 semantics tests.

Asm evidence: `llvm-objdump -dr --no-show-raw-insn <obj>` → REL32 relocs per `main$b_*`. Obj via `llvm-nm` in
`.crux/compiler/objects/`.

Thin=full proof (for A6 notes):
    cruxc build flat/main.cx --module-root flat --cache-root flat/.cc --release --lto=thin --emit-obj -o flat/objs
    MSYS_NO_PATHCONV=1 lld-link -nologo -lldsavetemps -force:unresolved -entry:main -subsystem:console \
      -opt:lldlto=2 -lldltocache:lnk/cache -out:lnk/x.exe objs/*.o   → only x.exe.0.* (regular LTO)

## 8. Format bump

- Build cache: `crux-cgu-copy-2`→`3` (`build_cache.cpp:872`), `crux-cgu-copies 1`→`2` (`:1068`, MAC domain
  `-mac-2`), CGU base `crux-cgu-18`→`19` (`:654`, policy change → old objs never reused; A2 = 19,
  A3 C5 `.copy` symbols = 20, A3 origin class = 21: unit CGU keys fold `origin=std|dep|root`, non-std
  instance shards fold the root id). Old caches → miss →
  rebuild, no migration. The std cache is keyed by compiler hash → self-invalidates (A7 checks).
- Manifest: `lto = "full"` added, `"thin"` kept as alias → no manifest/lock format change.
- No language/spec change. Spec 964-976 already allows cross-module body availability with a body-hash dependency.

## 9. Security review point

A5 (cache persistence): copies record v2 parse. Bound per-record callee count + name length + total size
(`copies_size_bound` `build_cache.cpp:1093`), verify MAC before any field is trusted, strict ascending names
(`well_formed`). Tests: truncated, oversized, wrong MAC, duplicate name → treated as miss. Nothing else touches
untrusted input.

## 10. Implementation notes

(fill at A7)

A3 (veyl hello_crux clean `--release`, CLYNX_STD_CACHE=off; counters deterministic, CPU / wall min of 3-5
interleaved, shared host ±20%):

| build | fns lowered | IR instrs | obj-gen CPU | wall | obj bytes | exe |
|---|---|---|---|---|---|---|
| base (pre-A1) | 33229 | 1356628 | 22491 ms | 4294 ms | 6866139 | 1918976 |
| main (A2) | 35560 | 1420348 | 24248 ms | 4592 ms | 6854751 | 1926656 |
| dep = std 700 B / 6 (dropped) | 35976 | 1475183 | 26127 ms | 4725 ms | 7273788 | 2049536 |
| A3 C5 only | 35560 | 1420348 | ≈ main (noise) | ≈ main | 6856016 | 1926656 |
| A3 C5 + class (dep = root) | 35560 | 1420348 | ≈ main (noise) | ≈ main | 6856016 | 1926656 |

- Dep 700 B vs base: +8.3% fns, +8.7% IR, +16% obj CPU, +10% wall → gate miss → parked (C1).
- C5 (`.copy` + fn pointer → original): same counters as main, obj +1265 B (+0.02%), exe size unchanged.
- C5 bug found on the way: a once-thunk cloned from a copied closure's callee kept its `.copy` symbol →
  defined twice (veyl ICE); thunks now clear `symbol`.
