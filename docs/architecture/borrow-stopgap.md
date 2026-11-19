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
Thread-local meter beside `liveness_loops()` (:86-95); `run()` (:1963) resets it + sets the budget. Units = facts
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
- S1: calibration table, F, k.
