# P3 frontend profile evidence (CONTENDED baseline)

Raw `--timings` JSON + gprofng hot-function text behind `docs/architecture/frontend-crux.md` `## Profile`
(P3 planner, 2026-11-28). Host was CONTENDED (Win CPU 41-71%): ratios hold, absolutes +10-40%. The quiet rerun
(P3.0 item 1) replaces these files in a quiet window.

- `t100k_*` / `tvx_*`: Windows, 100k gen seed 1 / Vortex shape seed 1 (`s` = serial, `p` = default threads).
- `l100k_*` / `lvx_*`: Linux (WSL ext4); `l100k_ob*` = warm one-body edits.
- `pvx_funcs.txt`: gprofng 2.42 functions by exclusive CPU, `cruxc check` Vortex, 1 thread.
