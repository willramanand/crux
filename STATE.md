# Crux status

Roadmap: `ROADMAP.md`. Spec: `docs/Crux_Language_Spec.md`. Std bar: `docs/architecture/std-standards.md`.

## Current
- **VF Vortex Friction Fixes Complete (2026-12-01):**
  - `V-003`: `crux-cgu-11` entry CGU key folds root-package test/bench table and non-test `StartupHooks`, invalidating stale test executables when only `test "..."` blocks change.
  - `V-004`: Public `std::env::current_exe(): OsString fails io::Error` exposed via `sys::exe_path`.
  - `V-005`: Added `std::time::{SystemTime, DateTime}` wall-clock & UTC/local calendar APIs (`clock_gettime`/`crux_rt_localtime` on POSIX, `GetSystemTimePreciseAsFileTime`/`SystemTimeToTzSpecificLocalTime` on Windows).
  - `V-007`: Embedded `longPathAware` manifest on `crux`, `cruxc`, and `cruxc0` (Windows) and added `crux --cache-dir` / `CRUX_CACHE_DIR` override for compiler + `c-source` caches.
  - `V-006` (scalar/SIMD noise parity): deferred by user request (`2026-12-01`) and excluded from `R10`.
- **P2 + P3 Complete & Hardened (`22e83d838`, 2026-12-01):**
  - All P2 + P3 full serial gates 100% GREEN (`G1`, `G8`, `G2` 154/154, `G7`, `G12`, `G3` 202/202, `G4` 196/196, `G10` TSan 196/196 0 warnings); `100k O0` one-body `229.6–239.7 ms < 300 ms`.

## Next
1. **`## R10` Runtime Codegen Performance & Fast Release Builds** (`ROADMAP.md`):
   - `&mut`/`&` LLVM `noalias`/`readonly`/`nonnull`/`dereferenceable`/`align`/`noundef`, `!prof` cold panic weights + `cold` panic blocks + `inbounds`, ThinLTO cross-module inlining, modern `target-cpu` presets, `-O3`, pre-LLVM IR slimming, `-ftime-report`, weight-balanced CGUs + cached ThinLTO, and `-O1`/`-O2` compile/link tuning (`V-006` deferred & excluded).

## User Review Pending
- Design calls: `D-P3.21-59`, `79-89`, `120-126`, `140-157`, `160-176`, `180-199`, `200-210`, `220-235`; `D1104-1125`; `D-GX.*`; `D-P2.*` (`docs/architecture/fast-builds-p2.md`, `frontend-crux.md`).
- Test updates: `test_self_x_carried_loans` (`move a`), `bodies-if-expr` (`3` `if-form` punts), `test_async_await_in_if_expression` (`2` accepts), UA test codes (`tests/test_compiler.py`), and CRLF fixtures (`tests/test_frontend_cx.py`).
- Policy/debt: `< 300 ms` 100k one-body acceptance (`budgets.json` unchanged), `1M O2` bench rows decision, slow fast-test relabeling, `crux check` UA2 interface-dispatch debt (`docs/hardening-debt.md`), `crux rename`/`fix` CLI backlog.

## Gotchas
- Main repo has user's uncommitted `examples/overflow.cx` + untracked files: never `git add .`, `commit -a`, `stash`, or `reset`.
- Shared-host gates (`G2/G3/G4/G10`): set `CRUX_LITMUS_MS=60000` and run heavy gates serially.
