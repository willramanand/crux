# Borrow-check stopgap (S1-S2)

ROADMAP.md:80-81 (after P1c, 0.3.14): bounded borrow-check work per body -> clear E0002, no hang. Real fix = R4 CFG
worklist (ROADMAP.md:173-177); it removes this bound once its linear-time tests pass. Calls D52-D54. Seams @5e4e7da.

## Problem
Nothing bounds one body since 1c removed the 1e6 step cap (fast-builds.md:717). Cases (fast-builds.md:723-760,
ROADMAP.md:174-176; Debug unless noted):
- 40 empty `while (c) {}` over `fn g(x: L16, c: bool)`: 31 s (300: > 138 s). Joins copy + merge every live result
  position: `unite(State)` borrowing.cpp:449-514, `unite(Value)` :377-391, State copy ctor :426-429.
- 4000 sequential loops: 15 s Release (State copy / unite / close O(locals) per loop).
- `nloops2` (nested loops, locals per level) ~d^4: 64 levels 48 s.
- Just under checker's 2^22 result floor: 60 `discard mk();` of L16 22.4 s / 1.8 s Release (`unknown()` :606-610).
- 260-link loan chain (`loop-rounds` ctest, CMakeLists.txt:318): 261+ rounds, 55 s; legit verdict test.
- Out of scope: long `::` type path (400k segments; parser / resolver, not borrow work) -> stays R4.

## Approach
Thread-local meter `borrow_work()` / `charge()` (src/borrowing.cpp, top of file); `run()` resets it + sets the budget. Units = facts
touched: State copy (sum of locals' facts + held + deferred), `unite(State)` / `unite(Value)` (b's facts),
`State::operator==` (:444-447), `unknown()` (positions built), 1 per `statement` (:1644) / `evaluate` (:1199) visit,
|Live| per liveness loop round (:178-190). Over budget -> `source.fail("E0002", ...)` at function span; Stop unwinds,
`check_borrows` (:1998-2010) merges diagnostics. Counts deterministic -> same verdict on every host.

## Calls (planner defaults; user may overrule)
52. D52 (S1): budget per body = max(F, k x body source bytes). F = Release units/s (slowest probe) x 0.5 s; k = 16 x
    max units/byte over legit corpus (examples/, suite fixtures, `gen_project.py` 100k, lowering_mix). Linear in
    source -> program total linear. Alt: fixed per-body cap (breaks no-arbitrary-limits rule).
53. D53 (S2): `--borrow-work-scale N` (default 1, 0 = unlimited) on `cruxc` + `crux check/build/run/test`, plumbed
    like `--error-limit` (main.cpp:374-380, project_main.cpp:224-228, :382-383): user cutoff, not a cap. Value joins
    P1c no-op manifest key (cached no-op must not skip a refusal). Alt: env-only hook.
54. D54 (S2): verdict tests over default budget (260-chain if S1 data says so; `test_nested_loop_verdicts`) run with
    `--borrow-work-scale 0`; legit stress tests (test_compiler.py:1837-1850, :5344-5365) pass at default. Alt: raise
    F above the chain (40-`while` class then stays slow).

87. D87 (S1 data -> S2): S2's "E0002 in <= 3 s Debug" conflicts with D52's F: a refusal costs F / Debug rate
    = 1.5-7.3 s Debug (rates below; Debug 10-35x slower than Release). Default: keep F (Release 0.5 s, all hosts
    same verdict); S2 asserts refusal CPU <= 10 s Debug (Debug measured, Release ~0.5 s). Alt: F from Debug rate x
    0.5 s (Release refuses after ~20 ms of work -> legit bodies near the floor refused).

100. D100 (S2, S1 review nit): a body that throws Stop (refused over budget, or any borrow error) still adds
    its units to `borrow_work` (`check_borrows(program, work)` accumulates before rethrow). Moot today: a failed
    run writes no timings file. Alt: count finished bodies only.

E0002 text: "borrow analysis of 'g' exceeds its work budget (<units> > <budget> for <n> source bytes); split the
function or pass --borrow-work-scale 0".

## Steps
### S1 [O] Meter + calibration (no enforcement)
- Meter + charge sites (Approach); timings counter `borrow_work` (sum; `json()` main.cpp:300, schema 0.2 additive),
  added to perf_gate.py:57 COUNTERS + expected.json re-record.
- Calibrate (scratch `C:\repos\tmp\stopgap`): units + wall time Debug / Release, each Problem case at 3 sizes + legit
  corpus. Units/s spread across probes <= 10x, else an uncharged work site -> charge it. Table + F, k in Notes.
- Test `test_borrow_work_counter`: same program twice -> equal counter; 2x straight-line lets -> ~2x units.
- Gates G1 G2 G7 G8; tip G3 G4. Stop if: spread still > 10x after two added sites -> report.

### S2 [S] Enforce + flag + tests
- Budget per D52 with S1's F, k; E0002 text above; flag D53 + `--help` lines.
- `test_borrow_work_budget` (RED: old binary times out at 30 s): each Problem case at its >= 10 s Debug size ->
  E0002 naming the fn in <= 3 s Debug; scale 0 + small size accepted; D54 tests. Fail-on-old in commit body.
- Docs: IMPLEMENTATION.md E0002 list, fast-builds.md "Borrow-checker scaling" note, ROADMAP tick; CMakeLists:2 0.3.14.
  Gates G1 G2 G7 G8 G3 G4.

## Format bump + security
0.3.13 -> 0.3.14 at S2; timings `borrow_work` additive (schema 0.2); expected.json re-recorded at S1; diagnostics
schema, cache key, capabilities unchanged. Security: untrusted source -> DoS bound; S2 tests = mitigation tests
(reviewer high); fuzz replay (borrow stage) must stay green.

## Notes (filled per step)
### S1 (branch stopgap-s1-meter)
Meter: `borrow_work()` + `charge()` (thread-local, saturating; `liveness_loops()` gone since R4a.3, sites remapped R4a.4); `run()` resets it,
`check_borrows` returns the sum -> `Counters::borrow_work` -> timings `counters.borrow_work`. Sites: State copy ctor
(`facts(State)`: per local 1 + value facts + pending results, + held + deferred args), `unite(Value)` (b's facts),
`unite(State)` (b's locals / held / deferred counts + a's held (dedupe scan) + facts of locals only in b),
`State::operator==` (other's facts), `unknown()` (value facts + words of its result paths: deep L16 paths are built
word by word; counting paths alone left `discard mk()` 10x cheaper per second than the rest), 1 per `statement` /
`evaluate`, |head| per liveness loop round. Value facts: 1 + refs (1 + permits + at) + absences + moves + results +
tags (1 + path + tags). No extra sites needed (spread in limits).

Calibration (Win, Debug `build/` + Release scratch, `cruxc check`, child CPU via job object; shared host, rates =
units / CPU s; probe sources = `C:\repos\tmp\stopgap\calibrate.py`, removed after):

| probe (shape) | Release n: units, CPU | Release units/s | Debug n: units, CPU | Debug units/s |
|---|---|---|---|---|
| whiles: N `while (c) {}`, `x: L16` live | 10/20/40: 12.4M/23.5M/45.8M, 1.1/2.3/4.3 s | 1.04-1.10e7 | 5/10/20: 6.8M/12.4M/23.5M, 4.3/8.1/15.9 s | 1.48-1.59e6 |
| seqloops: N `var aI; while (c) { aI += 1; }` | 1000/2000/4000: 10.1M/40.1M/160M, 0.3/1.1/4.7 s | 3.38-3.56e7 | 250/500/1000: 0.64M/2.5M/10.1M, 0.66/2.5/9.7 s | 0.97-1.03e6 |
| nloops2: d nested loops, 2 locals + borrow per level | 64/128/256: 0.13M/0.50M/1.99M, 16/47/125 ms | 1.07-1.59e7 | 32/64/128: 33k/128k/502k, 47/172/594 ms | 0.71-0.85e6 |
| nloops3: d nested loops, loan chain across levels | 32/64/128: 1.1M/8.3M/64.1M, 47 ms/0.27/2.6 s | 2.49-3.12e7 | 32/64: 1.1M/8.3M, 1.0/7.6 s | 1.09e6 |
| discards: N `discard mk();` of L16 | 15/30/60: 19.9M/38.6M/76.0M, 0.47/0.91/1.75 s | 4.25-4.34e7 | 8/15/30: 11.2M/19.9M/38.6M, 3.1/5.6/10.9 s | 3.55-3.57e6 |
| chain: N-link loan chain loop | 80/160/260: 2.8M/20.6M/85.8M, 0.11/0.64/2.75 s | 2.52-3.21e7 | 40/80/160: 0.40M/2.8M/20.6M, 0.34/1.9/13.6 s | 1.15-1.51e6 |

Spread (>= 100 ms CPU): Release 4.2x (whiles 1.04e7 .. discards 4.34e7), Debug 5.0x (nloops2 0.71e6 .. discards
3.57e6): <= 10x. Units scale with the known cost shapes (seqloops 4x per 2x n, chain ~cubic, nloops3 ~cubic).
This nloops2 shape is quadratic, not the ~d^4 of fast-builds.md (that source was not kept); nloops3 covers deep
nesting. Legit corpus (Release): examples/*.cx, `lowering_mix` 100 KB / 1 MB, `gen_project.py` 100k (`crux build`,
3.63 MB, 1.95M units): max 0.537 units/byte (gen_project 100k; mix 0.45-0.46, examples <= 0.45). Conformance
cases are old syntax (not accepted by `cruxc check`), skipped. Perf-gate 10k: cold 191574 units, noop 0.

- F = 1.04e7 units/s (whiles, slowest Release) x 0.5 s = **5.2e6 units**; k = 16 x 0.537 = 8.6 -> **k = 9**.
- At F: whiles over from ~5 `while`s (~1.1M units each over L16; refused after ~0.5 s Release / ~3.5 s Debug), 260-chain (85.8M) over budget (D54: run
  it with `--borrow-work-scale 0`; chain fits up to ~100 links), 60 discards over. Refusal Debug CPU 1.5-7.3 s (D87).
- Meter cost: computing facts walks what the copy / join walks (same order); perf gate counters unchanged except
  the new one; not a perf step (no A/B).

### S2 (branch stopgap-s2-enforce)
Enforce: `charge()` throws `WorkBudgetExceeded` (borrowing.cpp catches only Stop below `run()`) once the meter passes the thread-local
`borrow_budget()`; `BorrowChecker::run` sets it (RAII, back to UINT64_MAX on exit) from
`work_budget(span bytes, scale)` = scale x max(5.2e6, 9 x bytes) (saturating; 0 = UINT64_MAX), catches it, fails
E0002 (text above) at the function span; `check_borrows` merges diagnostics as before. Bytes = function span
(declaration start .. body end). Scale: `--borrow-work-scale N` on cruxc (E0005 on bad value) and crux
check/build/run/test (PKG0001, passed through), global like `--error-limit`; `NoopRequest::borrow_work_scale`
joins `noop_context_fields` (cruxc fast path + crux in-process D70 path).

Problem cases (Win Debug, wall ~ CPU, single thread; old = 0.3.13 accepted all):

| case (size) | old | new: E0002 at |
|---|---|---|
| whiles 30 x `while (c) {}`, `x: L16` | 25.2 s | 3.1 s |
| seqloops 1500 | 22.2 s | 6.3 s |
| nested loops 80, loan chain one level per loop | 18.1 s | 4.3 s |
| discards 40 `discard mk();` of L16 | 15.1 s | 2.3 s |
| chain 160 links | 14.3 s | 4.2 s |

All <= 10 s Debug (D87; Release ~0.5 s by construction). Tests: `test_borrow_work_budget` (5 cases, message
regex, CPU < 10 s; 5 temporaries just over the floor refused at scale 1, accepted at 0 / 2; 3 fit; per-body budget;
bad values E0005), `test_borrow_work_scale_joins_noop_key` (cruxc), `test_borrow_work_scale` (test_project: PKG0001,
pass-through, in-process no-op miss). Both no-op guards fail with the context field removed (checked). D54:
`loop-rounds` + `test_nested_loop_verdicts` pass `--borrow-work-scale 0`; legit stress tests
(`test_reference_analysis_limits`, result-position budgets) pass at default.

### R4a.5 recalibration (branch `r4a-5-recal`; r4-foundations.md D107, D144)
Engine = R4a.4 (loan worklist + CoW State, D142 / D143). Probes rebuilt in `C:\repos\tmp\r4a\` (`calibrate.py`,
`corpus.py`; removed after): the S1 shapes + a4's (widematch, borrowers, live borrowers, depth). Win, Debug `build/` +
Release scratch, `cruxc check --borrow-work-scale 0`; rate = units / `reference_loans` phase seconds (best of 2).

| probe | Release n: units, borrow ms | Release units/s | Debug n: units, borrow ms | Debug units/s |
|---|---|---|---|---|
| whiles (linear, 1.77 u/B) | 40000: 0.92M, 115 | 8.0e6 | 10000: 0.23M, 566 | 4.1e5 |
| seqloops (linear, 0.75) | 20000: 0.70M, 187 | 3.7e6 | 5000: 0.18M, 529 | 3.3e5 |
| widematch (linear, 0.35) | 32000: 0.38M, 93 | 4.1e6 | 8000: 96k, 332 | 2.9e5 |
| borrowers (linear, 0.47) | 40000: 0.64M, 171 | 3.7e6 | 10000: 0.16M, 630 | 2.5e5 |
| discards (linear, 0.31 at 60) | 60: 430, < 1 | - | - | - |
| live borrowers (8 n^2) | 2000: 32.0M, 358 | 9.0e7 | 1000: 8.0M, 1465 | 5.5e6 |
| nloops2 | 600: 75.1M, 316 | 2.4e8 | 300: 9.8M, 1005 | 9.7e6 |
| nloops3 | 300: 13.7M, 252 | 5.4e7 | 200: 4.8M, 2279 | 2.1e6 |
| depth | 600: 2.57M, 60 | 4.3e7 | 600: 2.57M, 1786 | 1.4e6 |
| chain | 260: 90.6M, 2084 | 4.3e7 | 120: 9.2M, 6170 | 1.5e6 |

- Legit corpus (Release): examples/*.cx, `lowering_mix` 100 KB / 1 MB, `gen_project.py` 100k (`crux build`, 3.63 MB,
  1.00M units = 0.276 u/B): max 0.378 u/B (lowering_mix 100 KB; was 0.537 before a4) -> k = 16 x 0.378 = 6.05 ->
  **k = 7** (D144).
- F: D52 (slowest Release rate of a shape that can pass the budget x 0.5 s) gives ~20M, but Debug runs these
  shapes at 1.4-9.7M units/s (Debug / Release 17-86x since a4), so ~20M breaks D87 (depth ~15 s). F stays
  **5.2e6** (D144). Linear shapes cannot reach the budget (u/B <= 1.8 < k), so their lower rates do not set F.
- Refusal at the floor, Debug CPU (D87 <= 10 s): chain 160 2.1 s (3 runs; the a4 ~10.4 s did not reproduce), chain
  200 1.8 s, nloops2 300 0.6 s, nloops3 240 0.8 s, live borrowers 1000 1.1 s; depth hits the nesting limit (E0002)
  near 700 before the budget (650: 3.0M units, accepted). Release ~0.05-0.13 s. No meter weight change.
- D54 re-sorted (D107): `test_nested_loop_verdicts` runs at the default budget (largest 0.42M units);
  `loop-rounds` (260-chain, 90.6M) stays lifted, its conflict verdict now E0202 (D109). `test_borrow_work_budget`
  gains the 160-link chain case (pinned before only by the a4 growth bound). `test_reference_analysis_limits`
  4097-param `forward` meters 5200271 (> F by 271; same on the a4 binary, so red on main since a4) -> lifted.
  Quadratic in reference arguments (each read scans every live param loan): R4b/c target, not a k/F input.
### R4a+.7 recalibration (branch `r4ap-sp7g`; borrow-sparse.md D441, D445-D448)
Engine = R4a+ sparse (sp7 slice 4b). `python -I scripts/borrow_calibrate.py --cruxc build/cruxc.exe --work
C:\repos\tmp\<short> --per-byte 32 --repeat 2` (committed helper), Win Debug, host loaded (77% CPU: CPU columns
indicative). Lifted units; max body = largest `CRUX_INTERNAL_BORROW_LOG` line.

| legit | bytes | units | u/B | bodies | max body units | F / max body |
|---|---|---|---|---|---|---|
| examples/*.cx (16 files) | 129-987 | 120-1468 | 0.61-1.69 | 1-4 | 673 (borrowed-enums main) | >= 7700 |
| lowering_mix 100 KB | 424403 | 834205 | **1.966** | 1565 | 534 | 9738 |
| lowering_mix 1 MB | 4274852 | 8343847 | 1.952 | 15628 | 534 | 9738 |
| gen 10k | 356401 | 524746 | 1.472 | 361 | 2804 | 1854 |
| gen 100k | 3628455 | 5347903 | 1.474 | 3555 | 3227 | 1611 |

- k = 16 x 1.966 = 31.5 -> **k = 32** (D445; was 7 at R4a.5's 0.378). k matters only for bodies > F / k = 162 KB
  (none in the corpus); every legit body fits F with >= 1600x headroom (D441's >= 2x met).
- F stays **5.2e6**: legit bodies are 3 orders below it, and the refusal CPU (below) is what bounds it (D87).

| refusal (budget_cases, default budget) | bytes | verdict | units | k x bytes | Debug CPU s |
|---|---|---|---|---|---|
| loan chain (240) | 7506 | accept (sparse, D409) | 37370 | 240192 | 0.06 |
| nested loops (480) | 22354 | accept (sparse, D446) | 157988 | 715328 | 0.36 |
| live borrowers (3000) | 141841 | E0002 | 5200003 | 4538912 | 1.69 |

- Every refusal <= 10 s Debug CPU (D87); the D181 15 s cap is gone. Linear shapes cannot reach the budget any more
  (max gated u/B 8 < k), so only superlinear bodies refuse: live borrowers (8 n^2) and defers x joins (D447:
  580 x 580 = 5.76M lifted, E0002 at the default, pinned).
- sp8 (D449): budget = min(8e6, max(F, k x bytes)); large adversarial refusals (`borrow_calibrate.py --large`,
  live borrowers, Debug CPU, quiet host): 330 KB 8.0M units 3.6 s, 1.3 MB 8.07M 7.4 s, 5 MB 8.37M 19.8 s (~10 s
  frontend). Before the cap (k = 32): 1.3 MB 41M 14.2 s, 5 MB 159M 58.8 s.
- Lifted no longer (D446): 4097-param `forward` (208965 units), accepted 260-link chain (41131). Still lifted:
  scaling / meter probes (they measure units), the rejecting 260-chain tail (D182 dense replay, cubic).
