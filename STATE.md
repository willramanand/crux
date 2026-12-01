# Crux status

Roadmap: `ROADMAP.md`. Spec: `docs/Crux_Language_Spec.md`. Std bar: `docs/architecture/std-standards.md`.

## Current
- **P2 + P3 Complete & Hardened (`51d923164`, 2026-12-01):**
  - `## P2` (parallel/incremental O0/O1/O2 codegen, module summaries, owned O0 instances, `--no-incremental`/`--verify-incremental`) and `## P3` (`--frontend=crux` default, data-oriented frontend + borrow + lowering parity) merged to `main` and signed off.
  - All gates **100% GREEN** (serial, `CRUX_LITMUS_MS=60000`): `G1` (3s), `G8` (148 files, 214s), `G2` (154/154, 702s), `G7` (1/1, 10s), `G12` (PASS), `G3` (202/202, 5117s), `G4` (196/196, 2113s), `G10` TSan (196/196, 7425s, 0 warnings).
- **Verified Benchmarks (`benchmarks/performance/2026-11-30/`):**
  - `phase_bench.py`: exit 0 (`0.14x–0.90x` vs `2026-11-28b`); `100k O0` cold `860.2 ms`, one-body `239.7 ms`.
  - `p2_signoff.py` (`d925b061c`): `classic-100k O0` cold `845.7 ms`, one-body `229.6 ms` (`< 300 ms` user-accepted; `budgets.json` kept strict), public `264.9 ms`, link-only `216.2 ms`, noop `39.2 ms`; `classic-1m O0` cold `6875.7 ms`, one-body `1231.7 ms`, public `1581.6 ms`; `vortex-build O0` cold `6557.2 ms`; `vortex-test O0` cold `6594.0 ms`.
  - `P2 a7` Win & Linux `O1`/`O2` Release: `20/20 PASS` on each host (`100k` Win `O1`/`O2` cold `1534`/`1742 ms`, one-body `357`/`387 ms`; Linux `1877.4`/`2210.5 ms`, one-body `337.1`/`362.5 ms`).
  - `lsp_bench.py --cases 100k`: all 100k budgets met (`cold_first_diagnostics` p95 `124.45 ms`, `completion` p95 `33.58 ms`, `edit_diagnostics` p95 `36.25 ms`, RSS `717.0 MiB`).

## Next
1. **`## VF` Vortex Friction Fixes** (`vortex-crux/docs/crux-friction.md`): `V-003` (`crux test` stale test-only cache), `V-004` (`std::env::current_exe()`), `V-005` (`std::time` wall clock), `V-007` (Windows `longPathAware` manifests + `crux --cache-dir`).
2. **`## R10` Runtime Codegen Performance & Fast Release Builds** (after `VF`): `V-006` SIMD/noise parity, `&mut`/`&` LLVM `noalias`/`readonly`/`nonnull`/`dereferenceable`/`align`/`noundef`, `!prof` cold panic weights + `cold` panic blocks + `inbounds`, ThinLTO, modern `target-cpu` presets, `-O3`, pre-LLVM IR slimming, `-ftime-report`, weight-balanced CGUs + cached ThinLTO, and `-O1`/`-O2` compile/link tuning.

## User Review Pending
- Design calls: `D-P3.21-59`, `79-89`, `120-126`, `140-157`, `160-176`, `180-199`, `200-210`, `220-235`; `D1104-1125`; `D-GX.*`; `D-P2.*` (`docs/architecture/fast-builds-p2.md`, `frontend-crux.md`).
- Test updates: `test_self_x_carried_loans` (`move a`), `bodies-if-expr` (`3` `if-form` punts), `test_async_await_in_if_expression` (`2` accepts), UA test codes (`tests/test_compiler.py`), and CRLF fixtures (`tests/test_frontend_cx.py`).
- Policy/debt: `< 300 ms` 100k one-body acceptance (`budgets.json` unchanged), `1M O2` bench rows decision, slow fast-test relabeling, `crux check` UA2 interface-dispatch debt (`docs/hardening-debt.md`), `crux rename`/`fix` CLI backlog.

## Gotchas
- Main repo has user's uncommitted `examples/overflow.cx` + untracked files: never `git add .`, `commit -a`, `stash`, or `reset`.
- Shared-host gates (`G2/G3/G4/G10`): set `CRUX_LITMUS_MS=60000` and run heavy gates serially.
